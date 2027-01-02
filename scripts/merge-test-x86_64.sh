#!/bin/bash
#
# merge-test-x86_64.sh -- the x86-64 entries a merge into the epic runs, and how each is judged (#616).
#
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
#
# Why this exists.  Each merge test so far was a script of its own, with its
# own list of entries, and entry 7 (state_test, #408) was in none of them: it
# said WRONG on every tree from #422 (12/08) to #616, and nothing ran it.  The
# list lives here now, beside the entries, and says for each one how it ends --
# the harness's verdict, or a verdict of its own for an entry that ends on
# purpose in a panic or a stop -- and, for the ones an unattended run cannot
# judge, why they are not run.  An entry added to grub.cfg and to nothing here
# is an entry no merge will run: say it here, one way or the other.  That
# sentence did not keep it so -- entry 49 (#659) was in neither list from 11/10
# to #755 -- so the script refuses to run until each entry of grub.cfg is in
# exactly one list and each list names only entries grub.cfg has (lists_cover).
#
# Usage:  scripts/merge-test-x86_64.sh [-a tcg|kvm|both | --kvm | --tcg] [-s SMP] [-o DIR] [-e "N ..."] [-G] [-L] [-P] [-C]
#   -a  accelerator(s), default both     -s  processors, default 4
#   --kvm, --tcg  one arm's accelerator, as ablate.sh tells it to every
#       Script: it runs: -a kvm or -a tcg, and with -a as well -a names it
#       or both (#1118)
#       (where two lines are then one boot -- -s 1 makes fourteen entries'
#       line without a count their "- 1" line -- it is booted once, and said)
#   -o  directory for the logs, default ./merge-test-logs, or beside the log
#       UROS_X86_64_LOG names, as ablate.sh's Script: runs name each arm's (#591)
#   -e  only these entries (to see one fail, or to rerun one); a merge runs them all
#   -G  no gdb stub; by default every run has one (-s, port 1234), so a run cut
#       short is walked by run-x86_64.sh before it is killed
#   -L  only ask whether each grub.cfg entry is run or said not run, and each
#       line's boot has a name of its own at the count the list is written
#       for, and say so: 0 if so, 1 if not.  ci/job.sh asks it before it
#       builds (#755, #776)
#   -P  only ask whether every patch of ablations/ still applies to this tree,
#       whether the sweep of every patch plans (#975), and whether every
#       self-test's string says a failure in the words run-x86_64.sh reads
#       (#839) and every summary says WRONG when an arm asked did not pass
#       (#1106), and say so: 0 if all three, 1 if not (#769).  A whole run asks
#       them too
#   -C  only say how many boots a run makes at -s, an accelerator, of the
#       entries -e names or of all, and boot none: 2 if two lines would write
#       one name.  ci/job.sh counts a round from it when it asks a count of
#       its own, at which lines can be one boot (#1030)
#   -J KIND HARNESS-OUT LOG [ENTRY [ACCELERATOR [SMP]]]
#       only judge: KIND's judge over what run-x86_64.sh printed and the boot's
#       log, as a run judges them after a boot, and boot none; say its result
#       and note, and exit 0 for "as it should be", 1 for WRONG.
#       harness-lifecycle-check.sh asks it of logs it makes (#1118)
#   -E LOGS [PATCHES]
#       only read every ablation's Expect against the fixed tree's boots in the
#       directory LOGS, a run's -o, that the patch's own Run: names -- the
#       patches of ablations/, or of PATCHES -- and boot none; say each match,
#       and exit 0 if none, 1 if one.  A whole run asks it of its own boots
#       (#1094)
# UROS_BUILD_DIR is passed through to run-x86_64.sh, so a build other than the
# default is tested the same way; its char build, which the entries marked @char
# boot, is that build's path with -char after it (#765); gpu_server is in the
# default build since #1108, so there is no gpu build beside it.  A run that refuses to
# start -- a bad option, the stub's port taken, the lists and grub.cfg not
# agreeing, the patches not asked, two lines that are not one boot with one
# name -- exits 2; otherwise it exits 1 if an entry was judged wrong, a patch
# of ablations/ no longer applies, a boot of the fixed tree matched a patch's
# Expect (#1094) or a self-test's string says a failure in words of its own,
# and 0 if every judged entry is as it should be, every patch
# applies and every string keeps the words.  How many were wrong is the last
# line's, "N wrong": a count as the status said 2 and 3 as well, which
# ablate.sh reads as a run that did not start (#782).  Sent SIGTERM, a run
# stops the boot it is running, says so of it in a verdict line whose result
# is "stopped", starts no other, prints its totals and dies of the signal
# (#951).

set -u
ACC=both
# The processor count ENTRIES is written for, and -s's default (#776).
SMP_LISTED=4
SMP=$SMP_LISTED
OUT=./merge-test-logs
# #755: run as a Script: of ablate.sh, which names the arm's own log in
# UROS_X86_64_LOG (#591), the boots' logs go beside it, a directory an arm,
# and not into a ./merge-test-logs of the caller's that every arm would share.
[ -n "${UROS_X86_64_LOG:-}" ] && OUT=${UROS_X86_64_LOG%.log}-merge-test
ONLY=""
STUB="-s"	# every run with the gdb stub: a run cut short is walked before it is killed (#526); -G turns it off
LISTS_ONLY=0
PATCHES_ONLY=0
COUNT_ONLY=0
JUDGE_KIND=""
FIXED_DIR=""
# 🔑 #1118: --kvm AND --tcg, ONE ARM'S ACCELERATOR, AS ABLATE.SH SAYS IT.
#
# ablate.sh gives every Script: it runs its arm's accelerator, --kvm under KVM
# and --tcg under TCG, and getopts, which reads a letter a flag, refused --kvm:
# a run of this script as a Script: could not be asked under KVM.  So each of
# the 19 ablations that ran it said "Accel: tcg", to be run in the one arm that
# was told nothing, and 13 of them booted under KVM by an -a kvm or -a both of
# their own -- the header saying an accelerator the boots did not have.  Taken
# out here, before getopts.  With -a as well, -a must name that accelerator or
# both: an arm said tcg that boots under KVM is refused, and is no longer said.
ARM_ACC=""
ACC_GIVEN=0
_args=()
for _x in "$@"; do
	case $_x in
	--kvm|--tcg)
		if [ -n "$ARM_ACC" ] && [ "$ARM_ACC" != "${_x#--}" ]; then
			echo "merge-test: --kvm and --tcg both given: one arm has one accelerator" >&2
			exit 2
		fi
		ARM_ACC=${_x#--} ;;
	*)	_args+=("$_x") ;;
	esac
done
set -- ${_args[@]+"${_args[@]}"}
while getopts "a:s:o:e:GLPCJ:E:" o; do
	case $o in
	J) JUDGE_KIND=$OPTARG ;;
	E) FIXED_DIR=$OPTARG ;;
	a) ACC=$OPTARG; ACC_GIVEN=1 ;;
	s) SMP=$OPTARG ;;
	o) OUT=$OPTARG ;;
	e) ONLY=" $OPTARG " ;;
	G) STUB="" ;;
	L) LISTS_ONLY=1 ;;
	P) PATCHES_ONLY=1 ;;
	C) COUNT_ONLY=1 ;;
	*) sed -n '/^# Usage:/,/^# judged wrong/p' "$0"; exit 2 ;;
	esac
done
if [ -n "$ARM_ACC" ]; then
	if [ $ACC_GIVEN = 0 ]; then
		ACC=$ARM_ACC
	elif [ "$ACC" != "$ARM_ACC" ] && [ "$ACC" != both ]; then
		echo "merge-test: --$ARM_ACC and -a $ACC: the arm is $ARM_ACC, and -a names it or both (#1118)" >&2
		exit 2
	fi
fi
case $ACC in
tcg) ACCS="tcg" ;;
kvm) ACCS="kvm" ;;
both) ACCS="tcg kvm" ;;
*) echo "merge-test: -a is tcg, kvm or both, not '$ACC'" >&2; exit 2 ;;
esac
HERE=$(cd "$(dirname "$0")/.." && pwd)
WRONG=0
# #705: the boots whose judge passed them with a question not asked, counted
# and named at the end, so that a question going unasked is seen in the total
# and not only read off its line.
UNASKED=0 UNASKED_WHERE=""
# And the boots that passed because a breakpoint nobody here armed was cleared
# and resumed (#742): what armed it was outside the guest, so they are as they
# should be, and counted apart so that how often it happens stays seen.
CAMEBACK=0 CAMEBACK_WHERE=""
# #1018: the boots whose kernel log lost bytes on the way to the wire, passed
# or failed, and of them those a judge passed on the harness's NOT SEEN WHOLE:
# neither a pass nor a WRONG, decided in #1018's body, so said as it should
# be with the words in the note, and counted apart, as a question not asked
# is.
LOST=0 UNSEEN=0 LOST_WHERE=""

# The entries, one per line: number, verdict, extra run-x86_64.sh options, and
# the processor count when it is not the run's.  @char among the options boots
# the char build instead of the build the run was given (#765; side_build
# below), @ush the ush build, typed at by scripts/ush-x86_64.py instead of
# booted by run-x86_64.sh (#952).  gpu_server is in the default build and
# bundle since #1108: entry 74's gpu.conf boots from it, and the @gpu mark and
# its side build have gone (#970).
#   harness   the harness's own verdict: "passed: reached the end, nothing unexplained",
#             or NOT SEEN WHOLE where the kernel's log lost bytes on the way to
#             the wire, which every judge that asks for the first takes too,
#             said in the note and counted apart (#1018)
#   fleet     the harness's verdict, of the default bundle, and gpu_server's
#             session on the display's driver, which a default boot without
#             gpu_server, or with one that bound nothing, does not say (#1108)
#   gpubench  the harness's verdict, of entry 77's gpubench.conf, and gpustat's two
#             timings, query_stats with its token and on a handle (#204)
#   fb        the harness's verdict, of entry 76's fb.conf, and fb_test's eight arms passed with the
#             console's two lines, the framebuffer handed to the task and
#             taken back -- what "harness" would pass a boot whose fb_test
#             said NOT ASKED, since no WRONG says so (#499) -- and the two
#             arms that io_claim_race asks of COM1 there (#1213)
#   bootfb    the harness's verdict, of entry 73's bootfb.conf: bootfb_test's
#             one arm passed, the console handing the framebuffer to a task,
#             and bootfb's own line that the screen is its -- what "harness"
#             would pass a bootfb that stayed without drawing -- and
#             display_test's ten, the session bootfb serves (#970)
#   disks     the harness's verdict, of entry 84's disks.conf, and the questions
#             of ahci_probe and virtio_blk_probe by their lines (#914): a chora
#             whose controller had no disk of a probe's says no WRONG, and
#             "harness" would pass it
#   net       the harness's verdict, of entry 85's net.conf, and the questions of
#             virtio_net_probe by their lines, of both of --probe-net's cards
#             (#978), for the same reason
#   flipc     the harness's verdict, of entry 86's flipc.conf: every arm of
#             flipc_test passed, and where the board has two processors none was
#             NOT ASKED -- the order between the two sides, and a poll beside a
#             commit, are asked of two at once, and "harness" would pass a boot
#             that asked neither -- and flipc_bench's file came back as it was
#             written, by FLIPC's fast path and by Mach, each way (#430)
#   blkq      the harness's verdict, of entry 87's blkq.conf, and blkq_test's fifteen
#             questions of the queues that chora serves disks by, asked of an AHCI
#             controller's and of virtio's and passed, all thirty (#965)
#   volumes   the harness's verdict, of entry 89's volumes.conf, and volume_test's eleven
#             questions of the partitions of chora's disks, all passed; and what the
#             host reads on those disks after the boot, where another system's
#             partitions are what they were (#967)
#   blkfs     the harness's verdict, of entry 88's blkfs.conf: ext_server has the
#             disks of --queue-root by their queues, "/" among them and one of them
#             a partition, but for the last, that it is not to mount (#967), and
#             xfile_test wrote on the second, was told of the third that a sync
#             of it had not reached the disk, and was asked both -- where a disk
#             is not mounted it says NOT ASKED, and "harness" would pass it (#965)
#   killed    the harness's verdict, of entry 91's killed.conf: the driver of a disk was
#             killed while a file and a partition of it were written, and started again
#             each time, whoever wrote was refused nothing, and the host read on the disk
#             what was said to be there (#968)
#   large     the harness's verdict, of entry 90's large.conf: xfile_test wrote in a
#             file system of 5 GiB past its first four, and the host read it back
#             there; and a file was made as large as one may be, and no larger (#725)
#   fbpanic   entry 75's fbpanic.conf: the console handing the framebuffer to
#             bootfb, then fbpanic's asking for the debugger and the panic it
#             gets, in that order -- the panic that the way down draws on a
#             screen it takes back from bootfb, which the 499-way-down-*
#             ablation reads off the screen (#499).  Not the harness's verdict,
#             which a panic makes WRONG
#   gpu       the harness's verdict, of entry 74's gpu.conf in the gpu build:
#             gpu_server's session on the display's driver, its session again
#             on the driver the HAL started again after gpu_test killed it, and
#             gpu_test's eight arms -- what "harness" would pass a gpu_server
#             that bound nothing and a gpu_test that never ran (#970, #499)
#   char      the harness's verdict, of the char build: COM1 handed over to
#             char_server, its klog forwarder started, and char_test's count of
#             arms -- what "harness" would pass a build without char_server
#             on, since nothing asks for them there (#765)
#   ush       ush-x86_64.py's count, of the ush build: every command it types
#             at the prompt printed its lines and gave the prompt back -- a
#             program's stdout on the controlling terminal, fork and execve
#             from a shell, a forked child's write on its terminal (#952)
#   msiplain  the harness's verdict, with QEMU's edu device (--edu): the
#             boot's plain-MSI test gave it a slot, enabled with one message
#             at the local APICs' address, rang it on that slot, was refused
#             a second slot for its one message, and found it disabled once
#             given back -- what "harness" would pass a kernel that never ran
#             the test, since no WRONG says so (#977)
#   pcifn     the harness's verdict, with two of QEMU's edu devices (--edu2):
#             pci_function_test's seven arms passed, and the kernel's two
#             refusals that make its claims -- the second edu refused to a
#             capability for the first's function, and the bus refused to a
#             capability for one function, which the HAL's own claim on the bus
#             would hide from the test (#982)
#   highbar   what "harness" asks, with a card whose memory is above 4 GiB
#             (--high-bar): hal_bar_test's thirteen arms passed, and among them
#             the two that read at both ends of that memory what the host
#             wrote there -- what "harness" would pass a test that found no
#             region up there and said NOT ASKED (#1125)
#   apart     the harness's verdict, with a switch on the board (--switch):
#             pci_apart_test's nine arms passed, and every function that has
#             access control took it, as the boot read it back -- what
#             "harness" would pass a test that found no such board and said
#             NOT ASKED (#1181)
#   beside    the harness's verdict, with two of QEMU's edu devices that are
#             functions of one (--edu-pair), which nothing keeps apart: the
#             HAL's driver of each drives it, and the kernel said that it gave
#             the second beside the first -- a driver refused its device is no
#             WRONG of the harness's.  And a card with 4 GiB of memory beside
#             the two, which the firmware puts from 4 GiB up: each edu's first
#             buffer has the address after it, where a domain's begin at it
#             (#1181)
#   group     the harness's verdict, with an edu and an xHCI controller behind
#             one bridge (--bridge): the kernel asked the group they are for a
#             domain and a message, and pci_group_test's eight arms passed --
#             what "harness" would pass a test that found no such board and said
#             NOT ASKED (#1179)
#   edus      the harness's verdict, with two edu devices behind one bridge
#             (--bridge edus): the HAL's driver of each drives it, the second is
#             given beside the first, and both have their buffers in one domain,
#             the addresses of a domain given to each in turn (#1179)
#   dmastop   the harness's verdict, with an edu device (--edu): dma_stop_test's
#             claims ended with the device's transfer under way, revoked and by
#             their driver's death, and nothing arrived after that -- what
#             "harness" would pass a test that found no edu.  Three arms more are
#             asked where nothing isolates the device; which were not, an end seen
#             too late for the device's 100 ms, is the note.  And a driver that
#             the policy does not trust with a device nothing confines had it
#             where an engine isolates it and nowhere else (#619).  And a page
#             that another task lent the device was nobody's, freed, while the
#             device wrote in it, or the device was kept from it (#1196).  And
#             where an engine isolates it, one that was said to take physical
#             addresses is stopped and waited for all the same (#1216)
#   msix      the harness's verdict, with the 82574L in place of the default
#             board's card (--e1000e): irq_claim_test's message-signalled
#             arms took a slot of 16 and up on the card it owns, gave it
#             back, and heard the card ring a slot -- what "harness" would
#             pass when the arms say NOT ASKED, as they do on the 82540EM,
#             which has no message to give (#590)
#   nopit     the harness's verdict on a board without the 8254 (--no-pit):
#             the TSC's calibration found channel 2 never moving, and the
#             tick's count and the probe's device interrupt said NOT ASKED in
#             the 8254's words -- where ten self-tests said WRONG of empty
#             windows, and what "harness" would pass if the lines were gone
#             (#679)
#   stop13    the name server stops at service_checkin, which grub.cfg says is
#             the designed end: a boot task that IS the name server has nothing
#             above it to answer the check-in.  Since #744 it checks in on its
#             own bootstrap port, which for a boot task is the kernel's master
#             port, and the answer is MIG's bad request ID, no longer an
#             invalid destination
#   ioapic    -Y's own line: "ioapic_race: PASS"
#   msirace   -m's own line: "msi_race: PASS"
#   panic2    -Z panics on purpose; scripts/double-panic-check.sh judges it
#   reach     the harness's verdict, entries for 32-bit apic ids, and a pin and an
#             MSI-X slot seen arriving at the processor they were aimed at (#659)
#   keptreach reach, of an x2APIC mode GRUB left on and the kernel kept: its
#             "kept as the firmware left it" line as well (#755)
#   earlypanic  -p panics on purpose before the boot processor has its page:
#             its message and the backtrace after it, and no protection fault
#             in their place (#665)
#   startret  -l: a thread whose first function returns stops the machine
#             NAMING it -- thread_begin_trampoline's panic with
#             start_return_body, and not context_thread_start's, which knows
#             only that "a thread function" returned;
#             scripts/start-return-check.sh judges it (#771)
#   pcidx     the harness's verdict and, where the processor offers PCID, -x's
#             mode (PCID without INVPCID) with pcid_test's [1] and [2] lines;
#             a pass on a question not asked says NOT ASKED in its verdict (#412)
#   pcidn     the harness's verdict, -n's line and pcid_test NOT ASKED, or no
#             PCID offered, said as NOT ASKED (#412)
#   pcidd     the harness's verdict and, where the processor offers PCID, the
#             default mode -- with INVPCID where the host has it, without where
#             it does not -- with pcid_test's [1], [2] and [3] lines (#412)
#   taskpanic -t panics inside a system call while another processor is held
#             in a task's code, and no processor reports a trap of its own
#             after it (#688); WRONG when -t gave up, two minutes of holds
#             and no second processor, as the boot had not ended (#1189)
#   ddbreport -t's panic with the debugger armed: before its first prompt the
#             debugger said the backtrace and every processor
#             (scripts/ddb-report-check.sh, #750); NOT ASKED when -t never
#             asked, so the prompt never opened, and WRONG when -t gave up
#             (#1189)
#   halted    the harness's verdict, and the console's final copy whole after
#             the machine stops (scripts/final-copy-check.sh, #702)
#   refusedfault  -j: a fault from ring 0 on a task's present page that SMAP or
#             SMEP refused is reported, not retried for ever; the probe's own
#             PASS/WRONG/NOT ASKED verdict (refused_fault_test, #750)
#   wakee     -w: wakee_test's PASS, and the harness's verdict -- the hand-off
#             reached the thread it named, and that thread ran elsewhere when
#             a thread above it took its waker's processor; NOT ASKED on one
#             processor (#777, #954)
#   idlewake  -s: idle_wake_test's [wait], [call] and [call busy] PASS, no
#             half WRONG, and the harness's verdict -- a thread bound to
#             another processor, woken while that processor waited, ran before
#             its next tick, in HLT under KVM without cpu-pm=on and under TCG,
#             in MWAIT where CPUID offers one; a cross-call to it was answered
#             in time while it waited, and while it ran a thread, each call
#             once; NOT ASKED on one processor (#738).  And idle_queue_test's
#             [queue] and [requeue] PASS: a thread queued beside a processor
#             that goes idle meanwhile is not left there (#1026)
#   chora     the harness's verdict, of entry 68, where bootstrap reads
#             chora.conf: bootstrap's line that -f chose it, the first chora's
#             three lines -- the claim, its registers mapped, an interrupt
#             taken -- the second chora's refused claim, and the kernel's line
#             refusing it, which names both tasks -- modload_test's count,
#             which chora.conf runs first -- and edu_probe's chora, on
#             QEMU's educational device (--edu): its interrupt taken by
#             message, the device driven, and a DMA round trip through it at
#             the address libdriver gave -- an IOVA from 4 GiB up where the
#             kernel isolates DMA, as entry 70 must, and a physical one
#             below 4 GiB where it does not, then again within the 28 bits
#             its reach is declared as, through the low IOVA window or memory
#             below 256 MiB, and a buffer within 20 bits refused; chora_test's
#             and modload_test's counts and the address read are the note
#             (#963, #973, #977, #978, #417)
# A processor count may be a whole -smp value: entry 14 with --socket1-cpu has
# two processors, APIC ids 0 and 64, in a MADT of 128 entries (#663).
# Entries 46 and 47 run in x2APIC mode: turned on by the kernel (-2), and left on
# by GRUB before the kernel, as a firmware that hands over in it does (#659).
# Entry 48 adds engines that take x2APIC ids (--iommu intel-eim, amd-xt),
# and 37 runs on processors 0 and 256, x2APIC mode left on by SeaBIOS, so that
# the interrupts aimed at 256 need all 32 bits; under KVM the harness asks
# those engines for the split irqchip.  Entry 49 is 47's mode with those
# engines: GRUB leaves x2APIC mode on, the kernel keeps it, and the same two
# engines remap it through entries for 32-bit ids (#755).
#
# #619: what isolates a device, in its three states.  A board with no engine is
# every row without --iommu; the engines on, which is what a boot that says
# nothing does, are entry 14 with --iommu intel and amd, and each half by itself
# is entries 16 and 37; and the engines left off by iommu=off are entry 81.
# Which of them a boot is in is asked of every one (run-x86_64.sh,
# engines_as_asked()).
# Entries 82 and 83, the second with iommu=off, end claims with their device's
# DMA under way in each of the three.
# Entry 68 once on a q35 board with no engine: the drivers that the HAL starts
# have their devices there by its line of policy, whose permission for a device
# that nothing confines is asked for nowhere an engine isolates.
ENTRIES="
0 pcidd
1 harness
5 harness
6 harness
7 harness
8 harness
9 harness
13 stop13
14 fleet
14 fleet - 1
14 harness --socket1-cpu 1,sockets=2,cores=64,maxcpus=128
14 char @char
14 ush @ush
14 msiplain --edu
14 pcifn --edu2
14 msix --e1000e
14 nopit --no-pit
14 highbar --iommu_intel_--high-bar
14 harness --iommu_amd
81 harness --iommu_intel
81 harness --iommu_amd
15 harness
16 harness --iommu_amd
16 harness --iommu_intel
16 apart --iommu_intel_--switch
36 harness --iommu_intel
37 harness --iommu_intel
37 msiplain --iommu_intel_--edu
38 harness --iommu_intel
36 harness --iommu_amd
36 apart --iommu_amd_--switch
36 group --iommu_intel_--bridge_pci
36 group --bridge_pcie_--iommu_intel-eim
36 group --iommu_amd_--bridge_pcie
36 group --bridge_pci_--iommu_amd-xt
37 harness --iommu_amd
38 harness --iommu_amd
38 hpetfsb --iommu_intel_--hpet_fsb
45 harness --iommu_intel
45 harness --iommu_amd
17 harness
21 halted
22 harness
22 hpetgaps - 6,sockets=2,cores=3
22 hpetfsb --hpet_fsb
23 ioapic
39 msirace --iommu_intel
24 panic2
40 earlypanic
58 startret
53 taskpanic
55 ddbreport
25 harness
26 harness
27 harness
28 harness
29 harness
29 harness - 1
30 harness
30 harness - 1
31 harness
31 harness - 1
32 harness
32 harness - 1
33 harness
33 harness - 1
34 harness
34 harness - 1
35 harness
35 harness - 1
3 harness
3 harness - 1
4 harness
4 harness - 1
20 harness
20 harness - 1
41 early
42 restart
42 restart --iommu_intel
43 restartcensus
44 restartpanic
52 restarthold
46 harness
46 harness - 1
47 harness
47 harness - 1
48 reach --iommu_intel-eim
48 reach --iommu_amd-xt
37 reach --socket1-cpu_--iommu_intel-eim 1,sockets=2,cores=256,maxcpus=512
37 reach --socket1-cpu_--iommu_amd-xt 1,sockets=2,cores=256,maxcpus=512
49 keptreach --iommu_intel-eim
49 keptreach --iommu_amd-xt
50 pcidx
51 pcidn
56 refusedfault
56 refusedfault - 1
59 harness
59 harness - 1
60 harness
60 harness - 1
61 harness
61 harness - 1
63 harness
63 harness - 1
64 harness
64 harness - 1
65 harness
65 harness - 1
67 wakee
67 wakee - 1
72 idlewake
72 idlewake - 1
73 bootfb
74 gpu
75 fbpanic
76 fb
76 fb - 1
77 gpubench
78 time
78 time - 1
79 tbtick
79 tbtick - 1
80 tbhpet32
80 tbhpet32 - 1
82 dmastop --edu
82 dmastop --edu_--iommu_intel
82 dmastop --edu_--iommu_amd
83 dmastop --edu
83 dmastop --edu_--iommu_intel
83 dmastop --edu_--iommu_amd
84 disks --probe-disks
84 disks --probe-disks_--iommu_intel
84 disks --probe-disks_--iommu_amd
85 net --probe-net
85 net --probe-net_--q35
85 net --probe-net_--iommu_intel
85 net --probe-net_--iommu_amd
87 blkq --queue-disks
87 blkq --queue-disks 1
87 blkq --queue-disks_--iommu_intel
87 blkq --queue-disks_--iommu_amd
88 blkfs --queue-root_ahci
88 blkfs --queue-root_virtio
88 blkfs --queue-root_ahci 1
88 blkfs --queue-root_virtio_--iommu_intel
88 blkfs --queue-root_ahci_--iommu_amd
89 volumes --volume-disks
89 volumes --volume-disks 1
89 volumes --volume-disks_--iommu_intel
89 volumes --volume-disks_--iommu_amd
90 large --queue-root_large
90 large --queue-root_large 1
91 killed
91 killed - 1
91 killed --iommu_intel
91 killed --iommu_amd
68 chora --testdev_--iommu_intel_--edu
68 chora --testdev_--iommu_intel_--edu 1
68 chora --testdev_--edu_--q35
70 chora --testdev_--edu_--iommu_intel
70 chora --testdev_--edu_--iommu_amd
70 beside --iommu_intel_--edu-pair
70 edus --iommu_intel_--bridge_edus
86 flipc
86 flipc - 1
"

# Not run, and why -- said on every run so the list cannot shrink in silence.
SKIPPED="
2: the double-fault self-test ends in 'no handler -- halted' on purpose; it needs a verdict of its own
10: -rB opens the debugger's prompt and waits for someone to type
11: -rL opens the debugger's prompt on a thread asleep and waits; scripts/ddb-sleeper.sh drives it
12: -rS stays up for the console door and never ends
18: the same boot as entry 14 since the hand-off went on by default (#777); it stays so that the numbers after it do
19: -B panics on purpose; it needs a verdict of its own
54: -e asks only of a build with UROS_SYSCALL_PROFILE, which a merge build is not; ablate.sh runs it with the widen patch, which compiles the profile in (#622)
57: -u asks only of a build whose mutex_unlock() calls the release-window probe, which a merge build's does not; ablate.sh runs it with the widen patch, which adds the call (#753)
62: -d asks only of a build whose master tick calls the dispatch probe, which a merge build's does not; ablate.sh runs it with the widen patch, which adds the call (#787)
66: -z asks only of a build whose thread_doassign() calls the window probe, which a merge build's does not; ablate.sh runs it with the widen patch, which adds the call (#787)
69: -r with chora.conf is for scripts/ddb-chora.py, which opens the debugger once chora drives the card and reads its task listing; nothing here writes to the serial line (#963)
71: census=1 asks a release kernel for the quiet census, and a merge build is a development kernel, which takes it in every boot: here it is entry 14; scripts/census-release-check.sh boots it with a release build (#1067)
"

# A boot's name: what its two logs are called, and what ci/job.sh's row()
# rebuilds out of its verdict line to find them.  No comma in it: an entry's
# -smp value may be a whole topology (entry 14's 1,sockets=2,cores=64,
# maxcpus=128), and ci/job.sh writes the name into a CSV whose columns commas
# separate.
boot_name() {	# entry accelerator -smp options-as-shown
	echo "e$1-$2${3//,/_}${4:+-${4##* }}"
}

# #957: a boot's verdict line, every one of them, in the one shape ci/job.sh's
# VERDICT_RE reads: "merge-test: entry E ACC -smp N [(OPTIONS) ]-- RESULT
# (KIND)[: LOG]".  It reads the kind up to its first ")", and a line it cannot
# read is a boot with no row, its logs not copied to failed/, and a round
# reported short -- the job's status 3, not the 1 of a WRONG.  A note quoting
# a test's own line did that: refused_fault_test's WRONG ends in "(#750)".  So
# the kind -- the judge's word and the note after it, whoever wrote the note
# -- is printed here with no parenthesis and on one line.  The options are
# the list's own, and lists_cover() refuses a parenthesis in them.
verdict_line() {	# entry accelerator -smp options-as-shown result kind [log]
	local kind=${6//[()]/}
	kind=${kind//[$'\n\r']/ }
	echo "merge-test: entry $1 $2 -smp $3 ${4:+($4) }-- $5 ($kind)${7:+: $7}"
}

# #776: the boots a run makes at -smp $1 of the entries in $2 (" N ... ", or
# empty for all), one in PLAN each: entry, verdict, options as the verdict
# line shows them, and -smp, apart by a unit separator.  Every boot removes
# the logs under its name before it starts (#694), so two boots under one
# name left one boot's logs for two verdict lines, and a WRONG line could name
# the log of a boot that passed.  A line whose name an earlier line has is not
# planned: it goes in SAME when it is that line's boot -- the same verdict and
# options at the same count, as fourteen entries' line without a count and
# their "- 1" line are at -s 1 -- and in CLASH when it is not.
plan_boots() {	# smp entries
	local e v opt cpus n line key
	local -A first=() named=()
	PLAN=() SAME=() CLASH=()
	while read -r e v opt cpus; do
		[ -n "$e" ] || continue
		[ -z "$2" ] || [[ "$2" == *" $e "* ]] || continue
		line="$e $v${opt:+ $opt}${cpus:+ $cpus}"
		[ "$opt" = "-" ] && opt=""
		opt=${opt//_/ }
		n=${cpus:-$1}
		key=$(boot_name "$e" "" "$n" "$opt")
		if [ -z "${first[$key]:-}" ]; then
			first[$key]="$v|$opt|$n"
			named[$key]=$line
			PLAN+=("$e"$'\x1f'"$v"$'\x1f'"$opt"$'\x1f'"$n")
		elif [ "${first[$key]}" = "$v|$opt|$n" ]; then
			SAME+=("'$line' is the boot of '${named[$key]}' at -smp $n")
		else
			CLASH+=("'$line' and '${named[$key]}' are not one boot, and at -smp $n both would write their logs as $(boot_name "$e" "<accelerator>" "$n" "$opt")")
		fi
	done <<< "$ENTRIES"
}

# #755: the two lists and grub.cfg agree, or nothing runs.  Entry 49, x2APIC
# mode left on with interrupts remapped (#659), went into grub.cfg on 11/10
# and into neither list, and no merge and no campaign booted it until #755:
# only the sentence at the top asked for it.  So an entry of grub.cfg in
# neither list, an entry in both, and a list naming an entry grub.cfg does not
# have are each a refusal, and named.  Entries are counted, not read by title:
# an entry's number is where it sits in grub.cfg.
GRUB_CFG=$HERE/uros/src/mach_kernel/x86_64/boot/grub.cfg
lists_cover() {
	local n e o opt title run skip known at asks bad=0
	n=$(grep -c '^menuentry ' "$GRUB_CFG")
	if [ "$n" -eq 0 ]; then
		echo "merge-test: lists: no menuentry read out of $GRUB_CFG" >&2
		return 1
	fi
	run=$(awk '$1 ~ /^[0-9]+$/ { print $1 }' <<< "$ENTRIES" | sort -un)
	skip=$(awk -F: '$1 ~ /^[0-9]+$/ { print $1 }' <<< "$SKIPPED" | sort -un)
	for ((e = 0; e < n; e++)); do
		grep -qx "$e" <<< "$run" && continue
		grep -qx "$e" <<< "$skip" && continue
		title=$(awk -v n="$e" '/^menuentry / { if (i++ == n) { sub(/^menuentry "/, ""); sub(/" \{$/, ""); print; exit } }' "$GRUB_CFG")
		echo "merge-test: lists: entry $e is in grub.cfg and in neither list -- run it in ENTRIES with a verdict, or say in SKIPPED why not: \"$title\"" >&2
		bad=1
	done
	for e in $run; do
		grep -qx "$e" <<< "$skip" || continue
		echo "merge-test: lists: entry $e is run in ENTRIES and said not run in SKIPPED" >&2
		bad=1
	done
	for e in $run $skip; do
		[ "$e" -lt "$n" ] && continue
		echo "merge-test: lists: entry $e is in a list, and grub.cfg has no entry $e: its $n entries are 0 to $((n - 1))" >&2
		bad=1
	done
	# #776: and no two lines with one name at the count the list is written
	# for, the one ci/job.sh boots it at: it counts a round as lines times
	# accelerators, and a line booted once would leave the round short.
	plan_boots "$SMP_LISTED" ""
	for e in "${SAME[@]}" "${CLASH[@]}"; do
		echo "merge-test: lists: $e -- at the count ENTRIES is written for, $SMP_LISTED, each line's boot needs a name of its own (#776)" >&2
		bad=1
	done
	# #957: and no parenthesis in a line's options, which its verdict lines
	# show between parentheses: ci/job.sh's VERDICT_RE ends them at the first
	# ")", and a verdict line it cannot read leaves its boot with no row.
	while read -r e _ opt _; do
		[[ $e =~ ^[0-9]+$ && $opt == *['()']* ]] || continue
		echo "merge-test: lists: entry $e's options $opt have a parenthesis, and its verdict lines show them between parentheses, which ci/job.sh reads only up to the first ')' (#957)" >&2
		bad=1
	done <<< "$ENTRIES"
	# #619: and each of a line's options is run-x86_64.sh's own.  One of qemu's
	# goes after the seconds, and a line's go before --entry, where the harness
	# takes it for them and does not start: a row on q35 was run by nothing.
	known=$(sed -nE 's/^\t(--[a-z0-9-]+)\)$/\1/p' "$HERE/scripts/run-x86_64.sh")
	while read -r e _ opt _; do
		[[ $e =~ ^[0-9]+$ && $opt == -?* ]] || continue
		for o in ${opt//_/ }; do
			[[ $o != -* ]] || grep -qxF -- "$o" <<< "$known" && continue
			echo "merge-test: lists: entry $e's option $o is not one of run-x86_64.sh's, which would not start with it before --entry (#619)" >&2
			bad=1
		done
	done <<< "$ENTRIES"
	# #417: and no verdict asks a boot's log for the end of a line with `$'.  The
	# console ends its lines in a carriage return, which `$' does not pass over:
	# the line is found in no boot, and every boot of the entry is said WRONG.
	while IFS=: read -r at asks; do
		echo "merge-test: lists: line $at asks a boot's log for the end of a line with \$, which is found in none, the console ending its lines in a carriage return (#417):${asks//[$'\t']/ }" >&2
		bad=1
	done < <(grep -nE "^[^#]*grep -[a-zA-Z]*[qco][a-zA-Z]* [^|]*[^\\\\]\\\$['\"] \"\\\$[f12]\"" "$HERE/scripts/merge-test-x86_64.sh")
	[ $bad = 0 ] &&
		echo "merge-test: lists: each of grub.cfg's $n entries is run or said not run: $(wc -w <<< "$run") run, $(wc -w <<< "$skip") not"
	return $bad
}
# #769: whether every patch of ablations/ still applies to this tree, asked of
# ablate.sh --check-all, which ci/job.sh asks too.  A merge moves the code under
# the patches, and one that rots a patch must not pass the test it is decided
# on: #757's merge passed this script, 160 boots and 0 wrong, rotted three
# patches, and only the campaign after the push said so, by failing.  Returns
# 0 if each applies, 1 if one does not, 2 if the question could not be asked;
# the verdict, one line, in PATCHES_SAID.
PATCHES_SAID=""
patches_apply() {
	local scratch out rc
	scratch=$(mktemp -d) || { PATCHES_SAID="merge-test: ablations: no scratch directory to ask in"; return 2; }
	out=$(UROS_ABLATE_DIR=$scratch "$HERE/scripts/ablate.sh" --check-all 2>&1)
	rc=$?
	rm -rf "$scratch"
	case $rc in
	0)	PATCHES_SAID=$(sed -n 's/^ablate: \(all .*\)$/merge-test: ablations: \1/p' <<< "$out")
		[ -n "$PATCHES_SAID" ] && return 0 ;;
	2)	PATCHES_SAID=$(sed -n 's/^ablate: \([0-9]* of the .* no longer apply .*\)$/merge-test: ablations: \1 -- WRONG (#769)/p' <<< "$out")
		[ -n "$PATCHES_SAID" ] && return 1 ;;
	esac
	printf '%s\n' "$out" | tail -n 10 >&2
	PATCHES_SAID="merge-test: ablations: ablate.sh --check-all did not answer (status $rc)"
	return 2
}
# #975: whether the sweep of every patch plans, asked of ci/job.sh --dry-run
# --sweep all, which is what the campaign's plan step runs.  A patch the sweep
# takes and ablate.sh refuses stops every sweep at its plan: six of #804's,
# judged on a machine's metal, did so from 02/11, and nobody started a sweep
# to see it.  Returns 0 if it plans, 1 if it refuses, 2 if the question could
# not be asked; the verdict, one line, in SWEEP_SAID.
SWEEP_SAID=""
sweep_plans() {
	local out rc n left hosted byhand
	out=$("$HERE/scripts/ci/job.sh" --dry-run --no-install --sweep all 2>&1)
	rc=$?
	case $rc in
	0)	n=$(sed -n 's/^job: a sweep instead of the merge test: [0-9]* of the \([0-9]*\) patches .*$/\1/p' <<< "$out")
		left=$(sed -n 's/^job: \([0-9]*\) patch(es) left out of all, as judged on a machine.s metal .*$/\1/p' <<< "$out")
		# #986: and those asked only on a host of their own, said apart.
		hosted=$(sed -n 's/^job: \([0-9]*\) patch(es) left out of all, as asked only on a host of their own .*$/\1/p' <<< "$out")
		byhand=$(sed -n 's/^job: \([0-9]*\) patch(es) left out of all, as run by hand, .*$/\1/p' <<< "$out")
		if [ -n "$n" ]; then
			SWEEP_SAID="merge-test: ablations: the sweep of every patch plans, $n patches, ${left:-none} left out as judged on a machine's metal${hosted:+, $hosted as asked only on a host of their own}${byhand:+, $byhand as run by hand, the i386 ones}"
			return 0
		fi ;;
	2)	SWEEP_SAID=$(sed -n 's/^job: \(ablate\.sh refuses [0-9]* of the [0-9]* patches of this sweep\)$/merge-test: ablations: the sweep of every patch does not plan, \1 -- WRONG (#975)/p' <<< "$out")
		[ -n "$SWEEP_SAID" ] && return 1 ;;
	esac
	printf '%s\n' "$out" | tail -n 10 >&2
	SWEEP_SAID="merge-test: ablations: ci/job.sh --dry-run --sweep all did not answer (status $rc)"
	return 2
}
# #839: whether every self-test's string says a failure in the words
# run-x86_64.sh reads, asked of scripts/self-test-words.py, which ci/job.sh
# asks too.  A failure said in capitals of its own -- "NOT refused?!" -- stands
# in the log of a boot this script calls as it should be: 53 lines of
# x86_64/boot/boot_c.c could, and 109 strings of uros/src/tests.  And whether
# every test's "N of M arms passed" says WRONG when an arm it asked did not
# pass (#1106): the harness waits for that line and does not compare N with M.
# Returns 0 if every string keeps both rules, 1 if one does not, 2 if the
# question could not be asked; the verdict, one line, in WORDS_SAID, and the
# strings on stderr.
WORDS_SAID=""
words_kept() {
	local out rc n s
	out=$(python3 "$HERE/scripts/self-test-words.py" 2>&1)
	rc=$?
	case $rc in
	0)	# #1106's review: the line of success names both rules, how many
		# summaries it read, and its own forms answered as they should.  A
		# script that lost #1106's rule or a reading of it, or found no
		# summary to read, answered nothing a merge can stand on, and is
		# said not to have answered.
		WORDS_SAID=$(sed -n 's/^self-test-words: \(every string .* (#839), and the [1-9][0-9]* summary line(s) of [1-9][0-9]* file(s) say WRONG .*, and its [1-9][0-9]* own forms answered as they should (#1106)\)$/merge-test: self-tests: \1/p' <<< "$out")
		[ -n "$WORDS_SAID" ] && return 0 ;;
	1)	n=$(sed -n 's/^self-test-words: \([0-9]*\) string(s) say .*$/\1/p' <<< "$out")
		s=$(sed -n 's/^self-test-words: \([0-9]*\) summary line(s) .*$/\1/p' <<< "$out")
		if [ -n "$n$s" ]; then
			grep -v '^self-test-words: ' <<< "$out" >&2
			WORDS_SAID="merge-test: self-tests: ${n:-0} string(s) say a failure in words of their own, ${s:-0} summary line(s) say no WRONG when fewer arms passed than were asked -- WRONG (#839, #1106)"
			return 1
		fi ;;
	esac
	printf '%s\n' "$out" | tail -n 10 >&2
	WORDS_SAID="merge-test: self-tests: scripts/self-test-words.py did not answer (status $rc)"
	return 2
}
# #1117: whether every program a bundle starts is a server, a test a session
# tool judges, or a test with a must_report pair, asked of
# scripts/bundle-pairs.py, which ci/job.sh asks too.  A test with no pair that
# stops dead is passed by omission: fperr_test's two arms were in the default
# bundle with none.  Returns 0 if every program is one of the three, 1 if one is
# not, 2 if the question could not be asked; the verdict, one line, in
# PAIRS_SAID, and the programs on stderr.
PAIRS_SAID=""
pairs_kept() {
	local out rc n
	out=$(python3 "$HERE/scripts/bundle-pairs.py" 2>&1)
	rc=$?
	case $rc in
	0)	PAIRS_SAID=$(sed -n 's/^bundle-pairs: \(every program of [1-9][0-9]* bundle(s), [1-9][0-9]* in all, .* ([1-9][0-9]* pairs read)\)$/merge-test: pairs: \1 (#1117)/p' <<< "$out")
		[ -n "$PAIRS_SAID" ] && return 0 ;;
	1)	n=$(grep -c '^bundle-pairs: .* -- WRONG' <<< "$out")
		if [ "$n" -gt 0 ]; then
			grep '^bundle-pairs: .* -- WRONG' <<< "$out" >&2
			PAIRS_SAID="merge-test: pairs: $n program(s) a bundle starts, no server, have no must_report pair -- WRONG (#1117)"
			return 1
		fi ;;
	esac
	printf '%s\n' "$out" | tail -n 10 >&2
	PAIRS_SAID="merge-test: pairs: scripts/bundle-pairs.py did not answer (status $rc)"
	return 2
}
# #1094: every ablation's Expect read against the fixed tree's boots that the
# patch's own Run: names, here.  ablate.sh calls an ablated boot CAUGHT when a
# line of it matches the Expect, so a fixed boot of the same entry that matches
# it says the ablated arm is caught whatever the patch takes out.  Since act_test
# [53] (06/11, #414) every boot of entry 14 printed 422-reloc's line, and only a
# giro's fixed arm said so, a month later: the sweep, which boots the ablated arm
# alone, read 422-reloc CAUGHT on 22/11 and on 29/11.  Read here, a test that
# prints an older patch's Expect shows up in the union that adds it.
#
# A patch is read where its Run: is the entry and the processor count and
# nothing else, against this run's boot of that entry at that count with no
# options of its own, under each accelerator its Accel: allows -- both where it
# has none, as a giro asks.  Read as ablate.sh reads, with ablate-match.sh, in
# the boot's serial log and in what run-x86_64.sh printed (#943, #1102).  Not
# read, and counted: a widen's (its Expect is its test's line of success, on
# purpose), and a patch with Script:, Screen:, Option: or Machine: lines, or
# a Run: with options of its own, or a base through its Over: lines, or theirs,
# that is a widen -- ablate.sh's fixed arm takes the widens of the patch's bases
# (659-optout-ignored's has 659-dmar-opts-out, without which -2 turns x2APIC
# on and says the line it expects) -- whose arms are not this run's boots; and a
# patch this run has no boot for -- of its entry, at its count, under an
# accelerator it allows -- which is not read either, and is counted apart, so
# that a directory of a few boots is not said to have read every patch.  Each
# match is a line of its own, WRONG; the counts, one line, in FIXED_SAID.
# Returns 0 if no boot matched, 1 if one did, 2 if the question could not be
# asked.
FIXED_SAID=""
# What each ablation of DIRECTORY asks, a line each and in their order: "read NAME
# ENTRY COUNT ACCELERATORS" for one that is read against this run's boots, "left
# NAME" for one whose arms are not they.  One awk reads all their headers (#1206):
# with a dozen processes a patch, and more for each of its bases, this took half a
# minute on OMEGA whether or not the run had a boot to read, and a merge test sent
# SIGTERM, which reads them before it says where it stopped, was taken for one that
# went on.  A base that is not in DIRECTORY counts as a widen, since what it would
# put in the fixed arm cannot be said.
fixed_plan() {	# ablations-directory
	local patches=("$1"/*.patch)
	[ -f "${patches[0]}" ] || return 0
	LC_ALL=C awk '
		# Whether P has a widen among its bases, through its Over: lines
		# and theirs, each asked once.
		function over_widen(p,	todo, seen, n, i, b) {
			todo[n = 1] = p
			while (n > 0) {
				p = todo[n--]
				for (i = 1; i <= bases[p]; i++) {
					b = base[p, i]
					if (b in seen)
						continue
					seen[b] = 1
					if (!(b in kind) || kind[b] == "widen")
						return 1
					todo[++n] = b
				}
			}
			return 0
		}
		FNR == 1 {
			p = FILENAME
			sub(/.*\//, "", p)
			name[++count] = p
			kind[p] = ""
			body = 0
		}
		/^diff --git / { body = 1 }
		body { next }
		/^Kind: / && kind[p] == "" { kind[p] = substr($0, 7) }
		/^Run: / && !(p in run) { run[p] = substr($0, 6) }
		/^Accel: / && !(p in accel) { accel[p] = substr($0, 8) }
		/^Over:/ { sub(/^Over: */, ""); base[p, ++bases[p]] = $0 }
		/^(Script|Screen|Option|Machine):/ { other[p] = 1 }
		/^Expect: / { expects[p] = 1 }
		END {
			for (k = 1; k <= count; k++) {
				p = name[k]
				if (kind[p] != "ablation")
					continue
				n = split(run[p], tok, " ")
				if (other[p] || n != 5 || tok[1] != "--entry" || tok[4] != "-smp" ||
				    over_widen(p)) {
					print "left", p
				} else if (expects[p]) {
					a = (p in accel) ? accel[p] : "tcg kvm"
					gsub(/,/, " ", a)
					print "read", p, tok[2], tok[5], a
				}
			}
		}' "${patches[@]}"
}
fixed_expects() {	# log-directory [ablations-directory]
	local dir=$1 abl=${2:-$HERE/ablations} what name e n accs a tag f h exp plan seen
	local nread=0 unbooted=0 left=0 hit=0
	local -A booted=() tags=()
	exp=$(mktemp) || { FIXED_SAID="merge-test: ablations: no scratch file to read the Expects in"; return 2; }
	if ! plan=$(fixed_plan "$abl"); then
		rm -f "$exp"
		FIXED_SAID="merge-test: ablations: the headers of $abl could not be read, so no Expect was read against a boot -- WRONG (#1094)"
		return 2
	fi
	while read -r what name e n accs; do
		case $what in
		read)	;;
		left)	left=$((left + 1))
			continue ;;
		*)	continue ;;
		esac
		name=${name%.patch}
		seen=0
		for a in $accs; do
			tag=${tags[$e $a $n]:=$(boot_name "$e" "$a" "$n" "")}
			f="$dir/$tag-full.log" h="$dir/$tag.log"
			[ -f "$f" ] || continue
			[ $seen = 1 ] || sed -n '/^diff --git /q; s/^Expect: //p' "$abl/$name.patch" > "$exp"
			seen=1
			booted[$tag]=1
			if "$HERE/scripts/ablate-match.sh" "$f" "$exp" ||
			   { [ -f "$h" ] && "$HERE/scripts/ablate-match.sh" "$h" "$exp"; }; then
				echo "merge-test: ablations: $name's Expect matched the fixed tree's boot of entry $e $a -smp $n, so its ablated arm is caught whatever it takes out -- WRONG (#1094)"
				hit=$((hit + 1))
				break
			fi
		done
		if [ $seen = 1 ]; then
			nread=$((nread + 1))
		else
			unbooted=$((unbooted + 1))
		fi
	done <<< "$plan"
	rm -f "$exp"
	FIXED_SAID="merge-test: ablations: $nread patches' Expects read against the fixed tree's ${#booted[@]} boots of their own entries, $hit matched; $unbooted not read, this run having no boot of their entry at their count under an accelerator they allow; $left not read, their arms not this run's boots (#1094)"
	[ $hit -eq 0 ]
}
# #1094: -E, only that question, over a directory of a run's logs -- its own
# patches, or those of the directory given after it -- and boot none.
if [ -n "$FIXED_DIR" ]; then
	shift $((OPTIND - 1))
	if [ ! -d "$FIXED_DIR" ] || { [ $# -gt 0 ] && [ ! -d "$1" ]; }; then
		echo "merge-test: -E asks for a directory of a run's logs, and of patches after it if any" >&2
		exit 2
	fi
	fixed_expects "$FIXED_DIR" "${1:-}"
	rc=$?
	echo "$FIXED_SAID"
	exit $rc
fi
if [ $LISTS_ONLY = 1 ]; then
	lists_cover
	exit
fi
if [ $PATCHES_ONLY = 1 ]; then
	patches_apply
	rc=$?
	echo "$PATCHES_SAID"
	sweep_plans
	src=$?
	echo "$SWEEP_SAID"
	[ $src -le $rc ] || rc=$src
	words_kept
	src=$?
	echo "$WORDS_SAID"
	[ $src -le $rc ] || rc=$src
	pairs_kept
	src=$?
	echo "$PAIRS_SAID"
	[ $src -le $rc ] || rc=$src
	exit $rc
fi
# #1030: how many boots a run makes at -s, without booting any.  ci/job.sh
# counts a round from it at a count of its own: at -s 1 fourteen entries' line
# without a count and their "- 1" line are one boot (#776), and a round counted
# as lines times accelerators would come out short.
if [ $COUNT_ONLY = 1 ]; then
	plan_boots "$SMP" "$ONLY"
	if [ ${#CLASH[@]} -gt 0 ]; then
		printf 'merge-test: %s -- run them at another -s, or give one a last option of its own (#776)\n' "${CLASH[@]}" >&2
		exit 2
	fi
	echo "merge-test: plan: ${#PLAN[@]} boots an accelerator at -smp $SMP"
	# #1118: and under which, so that what --kvm, --tcg and -a asked for
	# can be read off a run that boots nothing.
	echo "merge-test: plan: under $ACCS"
	exit 0
fi
# #951: a run sent SIGTERM stops the boot it is running, says so of that boot
# in a verdict line whose result is "stopped", starts no other, prints its
# totals as a whole run does, and dies of the signal.  ci/job.sh sends it at
# its time limit, and when it is sent SIGTERM itself, as at a cancel: a
# campaign job that ran out of GitHub's minutes was cut off in a boot, which
# left no row and no log, and its summary was never written.
# The trap passes the signal on to the boot, which run-x86_64.sh and
# ush-x86_64.py stop as they stop for a Ctrl-C, their qemu stopped and the
# lock given back.  So that it runs while a boot runs, the boot is a job
# waited for: a shell runs a trap only once the command it waits for in the
# foreground has ended (#801).  TERM and not INT: a SIGINT that comes while
# the shell waits for a $(...) is lost (#801), and a Ctrl-C reaches every
# process of the terminal's group anyway.
STOP=""
BOOT=""
trap 'STOP=TERM; [ -z "$BOOT" ] || kill -TERM "$BOOT" 2>/dev/null' TERM
# #1118: -J boots nothing, and none of a run's checks are its own: it goes on
# to the judges' functions, below which it judges and exits.
if [ -z "$JUDGE_KIND" ]; then
	lists_cover || exit 2
	plan_boots "$SMP" "$ONLY"
	if [ ${#CLASH[@]} -gt 0 ]; then
		printf 'merge-test: %s -- run them at another -s, or give one a last option of its own (#776)\n' "${CLASH[@]}" >&2
		exit 2
	fi
	patches_apply
	ROTTEN=$?
	echo "$PATCHES_SAID"
	[ $ROTTEN -le 1 ] || exit 2
	sweep_plans
	UNSWEPT=$?
	echo "$SWEEP_SAID"
	[ $UNSWEPT -le 1 ] || exit 2
	words_kept
	UNWORDED=$?
	echo "$WORDS_SAID"
	[ $UNWORDED -le 1 ] || exit 2
	pairs_kept
	UNPAIRED=$?
	echo "$PAIRS_SAID"
	[ $UNPAIRED -le 1 ] || exit 2
	mkdir -p "$OUT"
fi

# #412: the PCID entries' half of judge().  "Not offered" is taken at the
# kernel's word only where it can be true: under KVM on a host whose own
# processor has PCID it is a detection lost, WRONG; under TCG, or on a host
# without PCID, the flag had nothing to change, and the verdict says NOT ASKED,
# as it does when [1] or [2] could not judge -- a pass that asked nothing is
# not written as one that did (#412's second review).  NOTE carries the words.
host_has_pcid() { grep -qw pcid /proc/cpuinfo; }
host_has_invpcid() { grep -qw invpcid /proc/cpuinfo; }

pcid_judge() {	# x|n|d accelerator full-log
	local flag=$1 a=$2 f=$3 lacks
	if grep -aq 'UrMach x86-64: PCID not offered by this cpu' "$f"; then
		if [ "$a" = kvm ] && host_has_pcid; then
			NOTE="no PCID seen under KVM on a host that has it"
			return 1
		fi
		NOTE="NOT ASKED: no PCID offered"
		return 0
	fi
	# A refusal is a failure of x and d, named rather than silent: neither
	# reaches the merge test's machines -- KVM is exempt from the erratum
	# and every board has global pages -- so one that does is news (the
	# cloud audit of 14/10).
	if [ "$flag" != n ] && grep -aq 'UrMach x86-64: PCID off: ' "$f"; then
		NOTE="refused: $(grep -a -m1 -o 'UrMach x86-64: PCID off: [^,]*' "$f" | cut -c26-)"
		return 1
	fi
	# Which INVPCID words a mode may say is the host's to decide: where it
	# has INVPCID, -x must be what took it away, and the default must have
	# it (the cloud audit of 14/10: "which this cpu lacks" passed on a host
	# that had it, and nothing asked what the default mode was).
	if host_has_invpcid; then lacks='as -x asks'; else lacks='which this cpu lacks'; fi
	case $flag in
	x)	grep -aq "UrMach x86-64: PCID on, without INVPCID, $lacks" "$f" &&
			grep -aq 'pcid_test: \[1\] ' "$f" && grep -aq 'pcid_test: \[2\] ' "$f" || return 1
		grep -aqE 'pcid_test: \[[12]\] .*NOT ASKED' "$f" && NOTE="NOT ASKED by [1] or [2]"
		return 0 ;;
	d)	if host_has_invpcid; then
			grep -aq 'UrMach x86-64: PCID on, with INVPCID' "$f"
		else
			grep -aq 'UrMach x86-64: PCID on, without INVPCID, which this cpu lacks' "$f"
		fi && grep -aq 'pcid_test: \[1\] ' "$f" && grep -aq 'pcid_test: \[2\] ' "$f" &&
			grep -aq 'pcid_test: \[3\] ' "$f" || return 1
		grep -aqE 'pcid_test: \[[123]\] .*NOT ASKED' "$f" && NOTE="NOT ASKED by [1], [2] or [3]"
		return 0 ;;
	n)	grep -aq 'UrMach x86-64: PCID off, as -n asks' "$f" &&
			grep -aq 'pcid_test: NOT ASKED' "$f" ;;
	esac
}

# #688: whether -t held a processor at all, which the kernel says at the first
# hold.  A boot with no -t panic is then one of two things to look into: a
# processor held while none came inside the kernel, or no processor held.
taskpanic_held() {	# full-log
	if grep -aq "clock_event: -t holds cpu [0-9]* in a task's code, its first hold" "$1"; then
		echo "a processor was held, and no other came inside the kernel on a task's thread"
	else
		echo "no processor was ever held in a task's code"
	fi
}

# #1189: -t's own panic, the one after two minutes of holds in which no other
# processor came inside the kernel (#1019), is a boot that had not ended by
# then.  Both judges below took it for the panic they wait for, and it hid a
# stall: taskpanic_load's spinner had the only processor for good, and what
# waited behind it, its own task's end among them, never ran.  Of the 2712 boots
# of entries 53 and 55 at one processor on Actions up to 16/12, 32 lasted three
# minutes or more; one that ends takes 74 seconds at the most.  bootstrap says
# when the load's task ended, the note's second half.  Sets NOTE when -t gave up.
taskpanic_gave_up() {	# full-log
	grep -aq 'task_panic: asked for with -t, in a task.s code on cpu [0-9]*, and no other processor came inside the kernel' "$1" || return 1
	NOTE="-t gave up, the boot not at its end after two minutes of holds"
	if grep -aq "taskpanic_load' task terminated" "$1"; then
		NOTE+=", and taskpanic_load's task had ended"
	else
		NOTE+=", nor taskpanic_load's task, whose load is 30 seconds"
	fi
}

# #1018: the harness's verdict on a boot that reached its end with nothing
# unexplained: "passed", or "NOT SEEN WHOLE" where the kernel's log lost bytes
# on the way to the wire.  Every judge that asks for the one takes the other.
harness_ended() {	# log-of-the-harness
	grep -aqE '(passed|NOT SEEN WHOLE): reached the end, nothing unexplained' "$1"
}

# #1018: what the kernel's log lost on the way to the wire, from every line
# scripts/klog-losses.awk lists: "N bytes in K places", "at least N" where a
# line it lists gives no count -- it lists a loss said in any shape -- and
# "bytes in K places" where none does; nothing for a log that lost none.
klog_lost() {	# full-log
	awk -f "$HERE/scripts/klog-losses.awk" "$1" | awk '
		{ places++ }
		match($0, /is missing (up to )?[0-9]+ bytes here/) {
			t = substr($0, RSTART, RLENGTH)
			gsub(/[^0-9]/, "", t)
			bytes += t
			counted++
		}
		END {
			if (!places)
				exit
			p = places == 1 ? " place" : " places"
			if (!counted)
				print "bytes in " places p
			else if (counted < places)
				print "at least " bytes " bytes in " places p
			else
				print bytes " bytes in " places p
		}'
}

# #1118: the processors the board was given -- -smp's count, and each one a
# -device adds, which run-x86_64.sh says in its conditions' cpu field: the one
# --socket1-cpu adds on socket 1 (#663).  -smp 1,sockets=2,... with it is a
# board of two.
board_cpus() {	# -smp full-log
	local added
	added=$(grep -a -m1 '^  cpu:          ' "$2" | grep -o -- '-device [a-z0-9_-]*-cpu' | wc -l)
	echo $(( ${1%%,*} + added ))
}

# #1118: and a board given more than -smp's count must have them online, by
# the kernel's count once it has woken the others.  Entry 14's socket1 row was
# judged "harness" and entry 37's "reach", and a boot that lost the processor
# --socket1-cpu adds passed both, the second as one processor's NOT ASKED.
# Asked before every judge, and of no other board.  No parenthesis in the
# note: ci/job.sh reads a verdict up to the first closing one.
board_online() {	# -smp full-log
	local cpus online
	cpus=$(board_cpus "$1" "$2")
	[ "$cpus" -gt "${1%%,*}" ] || return 0
	online=$(sed -n 's/.*UrMach x86-64: woke [0-9]* processors, [0-9]* reported in — \([0-9]*\) online.*/\1/p' "$2" | tail -n 1)
	[ "$online" = "$cpus" ] && return 0
	NOTE="${online:-no count of} processors online of the board's $cpus, the one --socket1-cpu adds among them #663"
	return 1
}

# 🔑 #1118: AN ENTRY THAT EXISTS FOR A FLAG ASKS THAT THE FLAG TOOK EFFECT.
#
# #412's lesson, which -x and -n learned and these had not: a flag that stops
# arriving -- a parser that opened `-rB' as B and silently not r (ddb.c says
# how), a grub.cfg line that lost a letter -- takes its test or its mode with
# it, and the boot that is left passes "harness": a test that never starts
# opens no pair, and a mode never turned on is the default, which passes.
# Entry 46 exists for x2APIC turned on by -2 under a hypervisor (#659), and
# nothing asked for that line; state_test's second half under -G opens its
# pair on its own start.  Each entry judged "harness" whose boot exists for a
# flag says here the line its flag's taking effect says: the test's own lines,
# its start or its NOT ASKED among them, which no boot without the flag says
# -- none of them is in a boot of entry 14 -- or the mode's line.  Read on the
# boots of each, of victus from 12/12, where there are any: 4, 6, 17 and 20,
# which none ran here, are read in the kernel's source.  Entry 47 exists for
# the mode GRUB leaves on, which the kernel keeps.  Every line of an entry is
# asked; the note names the flags no line said, and no line's pattern: no
# parenthesis in a note, which ci/job.sh reads up to the first closing one.
# Entry, flag, ERE, a tab apart.
FLAG_LINES="
1	-r	UrMach x86-64: the debugger is armed \(-r\)
3	-C	clock_event: burn-in [a-z-]+ — [0-9]+ ticks in
4	-C	clock_event: burn-in [a-z-]+ — [0-9]+ ticks in
4	-T	clock_event: tsc-deadline (available|unavailable), skipped by -T
5	-P	preempt_test: (starting|NOT ASKED)
6	-F	fpu_stress: ([0-9]+ threads on processor|NOT ASKED)
7	-G	state_test: (the target is parked|NOT ASKED|WRONG — could not create the target|WRONG — the target never parked)
8	-A	ast_test: (arming AST_APC|NOT ASKED|WRONG — could not create the probe)
9	-M	pmap_bench: 
15	-r	UrMach x86-64: the debugger is armed \(-r\)
16	iommu=dma	UrMach x86-64: interrupt remapping is off — iommu= asked for it
17	-W	wait_preempt: (arming AST_BLOCK|NOT ASKED|WRONG — could not create the probe)
20	-C	clock_event: burn-in [a-z-]+ — [0-9]+ ticks in
20	-H	clock_event: [a-z-]+ (available|unavailable), skipped by -H
22	-H	clock_event: [a-z-]+ (available|unavailable), skipped by -H
25	-Q	handoff: 
25	-Q	swap_disable: 
26	-N	startup: the IPC direct thread switch is on \(-N
27	-O	swapper storm: 
28	-O	swapper storm: 
28	-N	startup: the IPC direct thread switch is on \(-N
29	-R	rcu_bench: 
30	-E	spl_test: (starting: [0-9]+ threads on [0-9]+ processors raise from zero|NOT ASKED)
31	-J	shootdown_test: 
32	-U	rcu_tick: 
33	-K	sprintf_test: 
34	-V	clear_wait_test: 
35	-c	census_test: 
36	iommu=on	UrMach x86-64: dma isolation IS ON
37	iommu=interrupts	UrMach x86-64: dma isolation is off — iommu=interrupts asked for it
38	-H	clock_event: [a-z-]+ (available|unavailable), skipped by -H
38	iommu=interrupts	UrMach x86-64: dma isolation is off — iommu=interrupts asked for it
45	-C	clock_event: burn-in [a-z-]+ — [0-9]+ ticks in
45	-H	clock_event: [a-z-]+ (available|unavailable), skipped by -H
45	iommu=interrupts	UrMach x86-64: dma isolation is off — iommu=interrupts asked for it
46	-2	UrMach x86-64: local apic in x2APIC mode, turned on by -2 
47	x2APIC mode left on by GRUB	UrMach x86-64: local apic in x2APIC mode, kept as the firmware left it
59	-o	timer_ref_test: 
60	-q	pset_test: 
60	-q	kthread_test: 
60	-q	assign_test: 
61	-k	rr_resume_test: 
61	-k	turn_test: 
61	-k	slice_test: 
63	-g	passover_test: 
64	-h	bound_ipi_test: 
65	-y	depress_ref_test: 
81	iommu=off	UrMach x86-64: dma isolation is off — iommu=off asked for it
"
flag_took() {	# entry full-log
	local k fl re unsaid=""
	while IFS=$'\t' read -r k fl re; do
		[ "$k" = "$1" ] || continue
		grep -aqE -- "$re" "$2" || unsaid="${unsaid:+$unsaid, }$fl"
	done <<< "$FLAG_LINES"
	[ -z "$unsaid" ] && return 0
	NOTE="nothing said that $unsaid took effect, which this entry exists for #1118"
	return 1
}

# #1118: clock_event's line of each processor of the board for the HPET's
# window 0, cpu 0 to the board's last, by the kernel's own numbers.
window0_every_cpu() {	# -smp full-log
	local c=0 cpus
	cpus=$(board_cpus "$1" "$2")
	while [ "$c" -lt "$cpus" ]; do
		grep -aqE "clock_event: cpu $c took [0-9]+ ticks in window 0," "$2" ||
			{ NOTE="no window-0 line of cpu $c, of the board's $cpus"; return 1; }
		c=$((c + 1))
	done
}

# #779: a question one processor cannot pose.  There the test says NOT ASKED
# -- alone, no other processor to pose it with -- and the boot goes on, so the
# verdict is the harness's and NOT ASKED, counted with the other questions not
# asked (#705).  At more processors the same words mean processors that never
# came, and the verdict stays WRONG.  #1118: one processor of the board's, not
# -smp's first field, which entry 37's socket1 rows give as 1; and where the
# test said its words, the note says which half failed -- a board of more, or
# a harness that did not pass the boot, which wakee's note named as
# wakee_test's NOT ASKED (the comment of 09/12 on #1118).
alone_ok() {	# -smp log-of-the-harness full-log the-test's-words-on-one-processor
	local cpus
	grep -aqF "$4" "$3" || return 1
	cpus=$(board_cpus "$1" "$3")
	if [ "$cpus" != 1 ]; then
		NOTE="NOT ASKED as one processor says it, on a board of $cpus"
		return 1
	fi
	if ! harness_ended "$2"; then
		NOTE="NOT ASKED on one processor, and the harness did not pass the boot"
		return 1
	fi
	NOTE="NOT ASKED: one processor"
}

# #914: the disk probes' questions, each by the line of one that passed: all six
# of ahci_probe, and of the two of virtio_blk_probe, the fast disk's four and the
# slow one's three.
disks_answered() {	# log
	local p a='ahci_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: ' v='virtio_blk_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: '
	for p in "$a" "$v"; do
		grep -aqE "${p}the controller opened [0-9]+ times, each time with the next thing it asks for refused: .*; 0 were kept \(#914\)" "$1" &&
			grep -aqE "${p}8 threads gave the disk 512 commands, [0-9]+ at a time at the most, in [0-9]+ ms: 0x0, 0 words read back wrong, 0 waited out, " "$1" &&
			grep -aqE "${p}a read whose interrupt was held back: 0x0 after [0-9]+ ms, of 300, the disk asked 1 time \(#914\)" "$1" &&
			grep -aqE "${p}a read past the end of the disk: 0x5, .* and the one after it 0x0 \(#914\)" "$1" &&
			grep -aqE "${p}[0-9]+ reads of a disk that takes its time: 0x0 in [0-9]+ ms, " "$1" &&
			grep -aqE "${p}a read given 200 ms of a disk that takes a second: 0x31 after [0-9]+ ms by the clock, 1 slot lost, and the one after it 0x0 " "$1" || return 1
	done
	grep -aqE "${a}6 of 6 questions of its disks passed" "$1" &&
		grep -aqE "${v}4 of 4 questions of its disks passed" "$1" &&
		grep -aqE "${v}3 of 3 questions of its disks passed" "$1"
}

# #978: virtio_net_probe's questions, each by the line of one that passed, of both
# cards: the one that goes by physical addresses and the one that goes by the
# platform's.  And the kernel's word of its DMA, by whether the boot said that it
# isolates devices.
net_answered() {	# log
	local p='virtio_net_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: ' kept='nothing confines it, to refuse any' a
	! grep -aq 'UrMach x86-64: dma isolation IS ON' "$1" || kept='the kernel refused none of it'
	for a in physical "the platform's"; do
		grep -aqE "${p}agreed on 0x[0-9a-f]+, .* and to go by $a addresses; its link is up, and queues of [0-9]+ and [0-9]+ entries ring by a message \(#978\)" "$1" || return 1
	done
	[ "$(grep -acE "${p}asked who has 10\.0\.2\.2 \(0x0\): [0-9a-f:]{17}, heard by its interrupt after [0-9]+ ms \(#978\)" "$1")" = 2 ] &&
		[ "$(grep -acE "${p}asked who has 10\.0\.2\.77, whom nobody is \(0x0\): silence for 300 ms \(#978\)" "$1")" = 2 ] &&
		[ "$(grep -acE "${p}8 threads asked 512 times, .*: 0x0, and 512 answers in [0-9]+ ms; [0-9]+ frames came, 0 of them amiss, and 0 sends waited out their time \(#978\)" "$1")" = 2 ] &&
		[ "$(grep -acE "${p}its DMA, buffers at 0x[0-9a-f]+ and on: $kept \(#978\)" "$1")" = 2 ] &&
		[ "$(grep -acE "${p}the controller opened [0-9]+ times, .*; 0 were kept \(#914\)" "$1")" = 2 ] &&
		[ "$(grep -acE "${p}6 of 6 questions of the card passed" "$1")" = 2 ]
}

# #914: edu_probe's commands that are slept for: one whose interrupt was held
# back, the device asked about it once and not in a loop; one that never ends,
# over by the clock; and many at a time, each told of its own and in time.
chora_commands() {	# log
	local p='edu_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: '
	grep -aqE "${p}a command whose interrupt was held back: .* the device asked 1 time, and done with it \(#914\)" "$1" &&
		grep -aqE "${p}a command that never ends: 0x31 after [0-9]+ ms by the clock, " "$1" &&
		grep -aqE "${p}[0-9]+ threads gave [0-9]+ commands .*: 0 had another answer than their own, 0 were told " "$1"
}

# #978: edu_probe's DMA round trip, and the kind of address it went through,
# echoed for the note.  Where the kernel says that it isolates DMA the
# address is an IOVA, from 4 GiB up (IOMMU_IOVA_BASE), nine hex digits or
# more; where it did not, it is physical, below 4 GiB on the harness's
# 512 MiB.  Entry 70 boots with an engine and must say so: a round trip there at
# a physical address is isolation gone from its boot, and not a pass.  The
# line's end is the kernel's count of the device's refused DMA: none of it
# refused where it translates, which confines edu, and nothing confining it
# where it does not -- so the IOVA and the confinement are read apart.
# #417: then edu's reach declared as its default 28 bits, which the kernel
# says, and the round trip again within them: from the low IOVA window,
# 1 MiB to 28 bits, where it translates; physical memory below 256 MiB
# where it does not.  Then 20 bits, where nothing is free: refused, and a
# buffer within 28 bits given after it, which a refusal that kept the page
# queues' lock would leave waiting for ever (#821).  And
# never libdriver's line that the kernel placed a buffer past the reach it
# was told, which would be the kernel's promise broken.
# #968: and where the kernel said that it refused the device, that it knows of each
# refusal, and had read out of the engine one that nobody asked about while the
# driver's processor was busy (#599, #686): the AHCI module's questions, until x86-64
# had it no more.
chora_dma() {	# entry full-log
	local p='edu_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: ' kind='0x[0-9a-f]{1,8}'
	local low='0x[0-9a-f]{1,7}' refused='on a device nothing confines' rt='a DMA round trip of 4096 bytes through the device.s buffer'
	if grep -aq 'UrMach x86-64: dma isolation IS ON' "$2"; then
		kind='0x[1-9a-f][0-9a-f]{8,}'
		low='0x(1[0-9a-f]{5}|[1-9a-f][0-9a-f]{6})'
		refused='and the kernel refused none of it'
	elif [ "$1" = 70 ]; then
		return 1
	fi
	grep -aqE "device: [0-9a-f]{2}:[0-9a-f]{2}\.[0-7].s DMA reaches 0xfffffff, and every address it is given from now on lies below" "$2" &&
		grep -aqE "${p}$rt within edu.s default 28 bits, at device address $low: every byte came back, $refused" "$2" &&
		grep -aqE "${p}a DMA buffer within 20 bits, where nothing is free: refused, 0x[0-9a-f]+" "$2" &&
		grep -aqE "${p}after it, a DMA buffer within 28 bits again: given, at device address $low([^0-9a-f]|\$)" "$2" &&
		! grep -aq 'the kernel placed a DMA buffer at device address' "$2" || return 1
	if grep -aqE "${p}before its first buffer the device was told to read memory at 0x[0-9a-f]+, and was refused it" "$2"; then
		grep -aqE "${p}8 reads of what it was not given, .*, and 0 reads that the kernel knows nothing of" "$2" &&
			grep -aqE "${p}one more, and 2\^32 cycles of its driver.s processor before the kernel was asked \(0x0\): " "$2" || return 1
	fi
	grep -aoE "${p}$rt, at device address $kind: every byte came back, $refused" "$2" | tail -n 1 | grep -oE '0x[0-9a-f]+: every' | cut -d: -f1 | grep .
}

judge() {	# entry verdict log-of-the-harness full-log accelerator -smp
	local e=$1 v=$2 h=$3 f=$4 a=$5 n=${6:-} out dma unasked
	NOTE=""
	board_online "${n:-1}" "$f" || return 1
	case $v in
	harness) harness_ended "$h" && flag_took "$e" "$f" ;;
	# #499: the default bundle's fb_test, which maps the framebuffer the
	# kernel publishes and reads the console step back and come back.  Its
	# count and the console's two lines are asked for: a fb_test that said
	# NOT ASKED -- no display device, or a gpu pool that took it -- passes
	# "harness" and tests nothing.
	# #970: entry 73, bootfb.conf, on which the HAL starts bootfb on the
	# display device.  bootfb_test passes once bootfb's chora checked in,
	# which a bootfb that found nothing to draw on does too, so the
	# console's handing the framebuffer over and bootfb's own line are
	# asked for as well.
	# #914: chora's AHCI and virtio drivers on disks of their own.  Commands are
	# slept for: as many as eight threads give, one whose interrupt is held
	# back, one that the disk refuses, and one of a disk that takes a second.
	# And what it asks for is given back on every way out of opening it.
	disks)	harness_ended "$h" && disks_answered "$f" &&
		NOTE="ahci_probe and virtio_blk_probe: every question of their disks passed" ;;
	net)	harness_ended "$h" && net_answered "$f" &&
		NOTE="virtio_net_probe: every question of both cards passed" ;;
	# #430: flipc_test counts what it asked and no more, so on two processors
	# what wants two is asked for by its being NOT ASKED nowhere.
	flipc)	harness_ended "$h" &&
		grep -aqE 'flipc_test: ([0-9]+) of \1 arms passed' "$f" &&
		grep -aqE 'flipc_bench: ([0-9]+) of \1 ways with the data that was written' "$f" &&
		{ [ "$(board_cpus "$n" "$f")" = 1 ] || ! grep -aqE 'flipc_test: \[[0-9]+\] NOT ASKED' "$f"; } &&
		NOTE="$(grep -aoE 'flipc_test: [0-9]+ of [0-9]+ arms passed' "$f" | tail -n 1); $(grep -aoE 'flipc_bench: [0-9]+ of [0-9]+ ways' "$f" | tail -n 1) with their data" ;;
	# #965: a question that was not asked has the count say so.
	blkq)	harness_ended "$h" &&
		grep -aq 'blkq_test: 36 of 36 arms passed' "$f" &&
		NOTE="blkq_test: 36 of 36 arms passed" ;;
	# #967: and what the host read on the disks afterwards.
	volumes) harness_ended "$h" &&
		grep -aq 'volume_test: 11 of 11 arms passed' "$f" &&
		grep -aq '^volume-disks: .* before the boot: the same' "$f" &&
		grep -aq '^volume-disks: what volume_test wrote, .*: there' "$f" &&
		NOTE="volume_test: 11 of 11 arms passed; other systems' partitions as they were" ;;
	blkfs)	harness_ended "$h" &&
		[ "$(grep -acE "^blk: '(serial:UROS-(ROOT|DISK3)|part:queue2)' is open .* by its queue" "$f")" = 3 ] &&
		grep -aqE "^ext2: (part:fourth is another system's, and is not mounted|the file system has [0-9]+ blocks of its device's, and there are [0-9]+ )" "$f" &&
		! grep -aq 'ext2: mount registered at "/mnt/disk1"' "$f" &&
		grep -aq 'ext2: mount registered at "/"' "$f" &&
		grep -aqE 'xfile_write: ([0-9]+) of \1 arms passed' "$f" &&
		grep -aqE 'xfile_unkept: ([0-9]+) of \1 arms passed' "$f" &&
		grep -aqE 'xfile-verify: ([0-9]+) of \1 checks passed' "$f" &&
		NOTE="ext_server's three disks by their queues; $(grep -aoE 'xfile_write: [0-9]+ of [0-9]+ arms' "$f" | tail -n 1), $(grep -aoE 'xfile_unkept: [0-9]+ of [0-9]+ arms' "$f" | tail -n 1), $(grep -aoE 'xfile-verify: [0-9]+ of [0-9]+ checks' "$f" | tail -n 1)" ;;
	# #968: whoever used the disk was refused nothing while its driver was killed, and the
	# host has read on it what was said to be there.
	killed)	harness_ended "$h" &&
		grep -aqE '^driver_killed_test: 6 of 6 arms passed' "$f" &&
		grep -aqE '^driver-killed-check: 2 of 2 checks passed' "$f" &&
		NOTE="$(grep -aoE 'driver_killed_test: .* killed: .*' "$f" | tail -n 1 | sed 's/^driver_killed_test: //' | tr -d '\r')" ;;
	# #725: written past 4 GiB, read back there by the host, and no file made larger than
	# one may be.
	large)	harness_ended "$h" &&
		grep -aqE '^xfile_write: ([0-9]+) of \1 arms passed' "$f" &&
		grep -aqE '^xfile_large: ([0-9]+) of \1 arms passed' "$f" &&
		grep -aqE '^past-4-gib: ([0-9]+) of \1 checks passed' "$f" &&
		grep -aqE '^xfile-verify: ([0-9]+) of \1 checks passed' "$f" &&
		NOTE="$(grep -aoE 'past-4-gib: \[2\] the [0-9]+ blocks .*' "$f" | tail -n 1 | tr -d '\r'); $(grep -aoE 'xfile_large: [0-9]+ of [0-9]+ arms' "$f" | tail -n 1)" ;;
	bootfb) harness_ended "$h" &&
		grep -aq 'bootfb_test: 1 of 1 arms passed' "$f" &&
		grep -aq 'display_test: 10 of 10 arms passed' "$f" &&
		grep -aq 'console: the framebuffer is handed to task' "$f" &&
		grep -aqE "bootfb@[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]: [0-9]+x[0-9]+x32, pitch [0-9]+, region [0-9]+ at offset 0x[0-9a-f]+: the screen is this task's" "$f" &&
		NOTE='bootfb_test: 1 of 1 arms passed; display_test: 10 of 10 arms passed' ;;
	# #499: a panic while bootfb holds the screen -- after the console
	# handed it over, which the line numbers say.
	fbpanic) ho=$(grep -an 'console: the framebuffer is handed to task' "$f" | head -n 1 | cut -d: -f1)
		pa=$(grep -anE 'panic\(cpu [0-9]+\): Debugger\("Debugger"\): the debugger is present but was not asked for' "$f" | head -n 1 | cut -d: -f1)
		[ -n "$ho" ] && [ -n "$pa" ] && [ "$ho" -lt "$pa" ] &&
		grep -aqE 'fbpanic: bootfb@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7] holds the screen; asking the kernel for its debugger' "$f" &&
		NOTE='the panic came while bootfb held the screen' ;;
	# #970: the gpu build's entry 74 -- gpu_server's session on the
	# display's driver, which drawing its console takes, and gpu_test.
	gpu) harness_ended "$h" &&
		grep -aq 'gpu_test: 12 of 12 arms passed' "$f" &&
		grep -aqE "gpu_server: display: [a-z0-9_]+@[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]'s session, [0-9]+x[0-9]+x32" "$f" &&
		grep -aqE "gpu_server: display: [a-z0-9_]+@[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]'s session again, the driver started again" "$f" &&
		NOTE='gpu_test: 12 of 12 arms passed' ;;
	# #204: entry 77's gpubench.conf -- gpustat's bench, query_stats's round
	# trip timed with its token and on a handle opened once with it.
	gpubench) harness_ended "$h" &&
		grep -aq 'gpu_query_stats round trip (#744)' "$f" &&
		grep -aq 'on a handle, the same (#204)' "$f" &&
		grep -aq 'gpustat: ended' "$f" &&
		NOTE='gpustat: a round trip with its token and one on a handle, timed' ;;
	# #1108: the default bundle, gpu_server in it since #1108 -- its session on
	# the display's driver is what says it bound bootfb, which the HAL starts
	# on the display device now that the default list leaves it the class.
	fleet) harness_ended "$h" &&
		grep -aqE "gpu_server: display: [a-z0-9_]+@[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]'s session, [0-9]+x[0-9]+x32" "$f" &&
		NOTE='gpu_server: its session on the display' ;;
	# #1024: entry 78's time.conf -- time_test's waits, nanosleep(),
	# mach_msg()'s receive timeout and, since #1025, clock_sleep() on the
	# realtime clock, timed at the kernel's TSC rate, alone in their boot;
	# and since #788 five arms of what a thread is charged for.  An arm that
	# says NOT ASKED is off the count, and is no pass here.  The kernel's
	# lines of the same time, its idle window and one arm of its timer, are
	# run-x86_64.sh's to ask of a development kernel, in this boot as in
	# every other.
	time) harness_ended "$h" &&
		grep -aq 'time_test: 14 of 14 arms passed' "$f" &&
		NOTE='time_test: 14 of 14 arms passed' ;;
	# #318: entries 79 and 80, the timebase forced onto the tick and onto
	# the HPET's counter read as a 32-bit count.  The source said is the
	# one forced; at more than one processor clock_walk read the clocks on
	# it from every processor -- at 80 across the count's wrap, which its
	# line must say was crossed.  clock_walk's and tsc_agree's own lines
	# are run-x86_64.sh's to ask, in this boot as in every other.
	tbtick) harness_ended "$h" &&
		grep -aq 'timebase: on the tick at [0-9]* Hz -- timebase=tick asks for it' "$f" &&
		NOTE='timebase: on the tick, as timebase=tick asks' ;;
	tbhpet32) harness_ended "$h" &&
		grep -aq "timebase: on the HPET's counter at [0-9]* Hz, read as a 32-bit count -- timebase=hpet32 asks for it" "$f" &&
		{ [ "$(board_cpus "$n" "$f")" = 1 ] || grep -aq 'clock_walk: the timebase.s 32-bit count, .*: it wrapped inside the walk' "$f"; } &&
		NOTE='timebase: on the HPET as a 32-bit count, as timebase=hpet32 asks' ;;
	fb) harness_ended "$h" &&
		grep -aq 'fb_test: 8 of 8 arms passed' "$f" &&
		grep -aq 'console: the framebuffer is handed to task' "$f" &&
		grep -aq "console: the framebuffer is this kernel's again" "$f" &&
		grep -aq 'io_claim_race: 2 of 2 arms passed' "$f" &&
		NOTE='fb_test: 8 of 8 arms passed; io_claim_race: 2 of 2 arms passed' ;;
	# #765: the char build -- char_server in the bundle.  Its three lines are
	# asked for because nothing else does: a bundle without char_server
	# passes "harness", and run-x86_64.sh's pair for char_test opens only on
	# its start.  The count goes into the verdict as char_test printed it.
	# #1118: and compared -- every arm asked passed, and none but [2] said
	# NOT ASKED.  An arm that says it is taken off the count, so "2 of 2"
	# passed without [3], the COM1 ownership check this build exists for;
	# [2] is what was typed, which an unattended boot asks of nobody.
	char) harness_ended "$h" &&
		grep -aq 'console: COM1 handed over to its driver' "$f" &&
		grep -aq "char_server: forwarding the kernel's klog to the tty it now owns" "$f" &&
		out=$(grep -aoE 'char_test: [0-9]+ of [0-9]+ arms passed' "$f" | tail -n 1) &&
		[ -n "$out" ] && NOTE=$out &&
		unasked=$(grep -aoE 'char_test: \[[0-9]+\] NOT ASKED' "$f" | grep -oE '\[[0-9]+\]' | grep -vx '\[2\]' | tr '\n' ' ') &&
		{ [ -z "$unasked" ] || { NOTE="char_test did not ask ${unasked% }: $out"; false; }; } &&
		{ out=${out#char_test: }; [ "${out%% of *}" = "$(printf '%s' "${out#* of }" | cut -d' ' -f1)" ] ||
		  { NOTE="char_test: $out, an arm it asked did not pass"; false; }; } ;;
	# #952: the ush build, typed at by ush-x86_64.py.  Its count is the
	# verdict, every command of its list answered and at least one: a
	# session that stopped at a command says fewer, and one that never got
	# to the prompt says none.  #958: and when it is not, the note says why:
	# the count where the session got that far, or else the script's last
	# line, which says what it read when it stopped before typing -- at its
	# prompt, a root disk that ext2 never said was ready.
	ush) out=$(grep -aoE '^ush-x86_64: [0-9]+ of [0-9]+ commands answered' "$h" | tail -n 1)
		out=${out#ush-x86_64: }
		if [ -n "$out" ] && [ "${out%% *}" -gt 0 ] &&
		   [ "${out%% *}" = "$(echo "$out" | cut -d' ' -f3)" ]; then
			NOTE=$out
		else
			[ -n "$out" ] ||
				out=$(grep -av -e '^ *$' -e '^ush-x86_64: log: ' "$h" | tail -n 1 | sed 's/^ush-x86_64: //')
			NOTE=$out
			false
		fi ;;
	stop13) grep -aq 'name_server: service_checkin: (ipc/mig) bad request message ID' "$f" ;;
	# #1118: the test's PASS and the harness's end, as alone_ok asks for its
	# NOT ASKED -- a boot the harness FAILED, for a WRONG of another program
	# or a pair never closed, was passed on one line of the test's.
	ioapic) { harness_ended "$h" && grep -aq 'ioapic_race: PASS' "$f"; } ||
		alone_ok "$n" "$h" "$f" 'ioapic_race: NOT ASKED — alone' ;;
	# #663: numbered with gaps -- APIC ids 0-2 and 4-6, as pavillion's are
	# 0-5 and 8-13 -- every processor takes the HPET's tick in window 0.
	# #1118: each processor of the board says its line: cpu 5's alone was
	# asked, and a boot that lost cpu 3 or 4 of the gapped topology passed.
	hpetgaps) harness_ended "$h" &&
		window0_every_cpu "$n" "$f" &&
		! grep -aqE 'took [0-9] ticks in window 0,' "$f" ;;
	msirace) { harness_ended "$h" && grep -aq 'msi_race: PASS' "$f"; } ||
		alone_ok "$n" "$h" "$f" 'msi_race: NOT ASKED — alone' ;;
	# #977: the boot's plain-MSI test of QEMU's edu device (--edu), on the
	# default board and on entry 37, which remaps interrupts where the
	# engine can: under TCG, so that the message is the remapped one, and
	# not under KVM, where QEMU's intel-iommu remaps nothing without
	# intremap=on.  The harness reads its WRONG lines; these are the four
	# lines that make its claims, since a test that never ran says no WRONG.
	msiplain) harness_ended "$h" &&
		grep -aqE 'plain MSI: the edu device at 00:[0-9]+\.0 was given slot [0-9]+, .* enabled, one message, at the local APICs. address' "$f" &&
		grep -aq 'plain MSI: edu was asked to raise .* a device wrote the message the kernel put in its capability, and it arrived as an interrupt' "$f" &&
		grep -aq 'plain MSI: asked again, the same function was refused a second slot' "$f" &&
		grep -aq 'plain MSI: given back, its control word reads .* disabled, so the device can no longer send it' "$f" ;;
	# #982: a capability for one function claims it and no other, and never
	# the bus -- the test's count, and the two refusals said by the kernel.
	pcifn) harness_ended "$h" &&
		grep -aq 'pci_function_test: 7 of 7 arms passed' "$f" &&
		grep -aq 'REFUSED to task .* its capability does not cover this function with any device operation' "$f" &&
		grep -aq 'device: the bus REFUSED to task .* a capability for one function claims no bus' "$f" ;;
	# #1125: a region above 4 GiB, as the HAL reports it and the kernel
	# maps it, with what the host wrote in it at both ends.
	highbar) harness_ended "$h" && flag_took "$e" "$f" &&
		grep -aq 'hal_bar: 13 of 13 arms passed' "$f" ;;
	# #1181: devices that nothing keeps apart go to one task, and a claim
	# does not reach what keeps the others apart.  The boot's line is asked
	# for with one number twice: a function that did not take what it offers
	# is no WRONG of its own, since what is behind it is then joined.
	apart)	harness_ended "$h" &&
		grep -aq 'pci_apart_test: 9 of 9 arms passed' "$f" &&
		grep -aqE 'requests between devices: access control turned on in ([1-9][0-9]*) of \1 function' "$f" ;;
	# #1181: and two that are both let be beside each other go to a task each.
	beside)	harness_ended "$h" &&
		[ "$(grep -aoE 'edu_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[01]: edu_probe drives the device' "$f" | sort -u | wc -l)" = 2 ] &&
		grep -aqE 'device: [0-9a-f]{2}:[0-9a-f]{2}\.[01] is given beside 1 device\(s\) of other tasks .* \(edu_probe@' "$f" &&
		grep -aq 'no buffer is given an address from 0x0000000100000000 to 0x00000001ffffffff, which ' "$f" &&
		[ "$(grep -aoE 'edu_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[01]: a DMA round trip of 4096 bytes through the device.s buffer, at device address 0x200000000: ' "$f" | sort -u | wc -l)" = 2 ] ;;
	# #1179: what shares an id has one domain, on the board that has some; and
	# of two that have a driver each, no two first buffers have one address.
	group)	harness_ended "$h" &&
		grep -aqE 'startup: iommu: 1 group\(s\) of 2 functions in all, .*: each group was closed as one, given one domain, and let go of -- PASS' "$f" &&
		grep -aq 'pci_group_test: 8 of 8 arms passed' "$f" ;;
	edus)	harness_ended "$h" &&
		[ "$(grep -aoE 'edu_probe@[0-9a-f]{2}:0[12]\.0: edu_probe drives the device' "$f" | sort -u | wc -l)" = 2 ] &&
		grep -aqE 'device: [0-9a-f]{2}:0[12]\.0 is given beside 1 device\(s\) of other tasks .* \(edu_probe@' "$f" &&
		[ "$(grep -aoE 'iommu: [0-9a-f]{2}:0[12]\.0 is now in the one domain of its group, and sees its first buffer at 0x10000[01]000 ' "$f" | grep -oE '0x[0-9a-f]+' | sort -u | wc -l)" = 2 ] ;;
	# #619: [4], [5] and [16] (#1210) are asked where nothing isolates the
	# device, and the others on every board.  Those this row is for have to
	# have been asked:
	# a NOT ASKED passes the harness.  #1196: [9] and [11] among them, a
	# page that was lent and freed, and it is nobody's while the device
	# writes in it, or the device is kept from it.  #1216: and [17] and [18],
	# where the test did not find that nothing isolates the device.  #965: and
	# [23], a buffer that was lent as a whole.
	dmastop) harness_ended "$h" &&
		{ grep -aqF 'dma_stop_test: [17] to [22] NOT ASKED -- nothing isolates a device here' "$f" ||
		  { grep -aqE 'dma_stop_test: \[17\] said to take physical addresses \(0x0\), of a page at 0x[0-9a-f]+ 4096 bytes came, and its claim over its bus mastering was off' "$f" &&
		    grep -aqE "dma_stop_test: \[18\] a page lent to the device, freed by its owner .*nobody's until this task had said that the device was done with it, and then this task's" "$f"; }; } &&
		grep -aqE 'dma_stop_test: ([0-9]+) of \1 arms passed' "$f" &&
		grep -aqE "dma_stop_test: \[9\] a page lent to the device, freed by its owner .*(nobody's until this task had said that the device was done with it, and then this task's|: 0 bytes of what it wrote there changed)" "$f" &&
		grep -aqE 'dma_stop_test: \[11\] [0-9]+ pages lent to the device and let go of, ' "$f" &&
		grep -aqE 'dma_stop_test: \[14\] a list of [0-9]+ pages for a device that reaches 0x[0-9a-f]+: 0x0, and 0 of them lie past it' "$f" &&
		grep -aqE 'dma_stop_test: \[15\] a page lent to a device that reaches 0x[0-9a-f]+, past it: carried for the device both ways, and ([0-9]+) of \1 asks answered as they should be' "$f" &&
		grep -aqE 'dma_stop_test: \[23\] a buffer of ([0-9]+) pages lent to the device and asked for as a whole \(0x0\): \1 pages, \1 of them where each is said to be alone' "$f" &&
		grep -aqE "dma_stop_test: \[2\] its driver's capability revoked with a page under way, in [0-9]+ ms \(0x0\): 0 bytes came after that" "$f" &&
		grep -aqE 'dma_stop_test: \[3\] its driver dead with a page under way into a buffer lent to it, in [0-9]+ ms: 0 bytes came after that' "$f" &&
		{ unasked=$(grep -aoE 'dma_stop_test: \[[0-9]+\] NOT ASKED' "$f" | grep -oE '\[[0-9]+\]' | tr '\n' ' ')
		  [ -z "$unasked" ] || NOTE="NOT ASKED: $unasked"; } ;;
	# #590: irq_claim_test's message-signalled arms on a card that has a
	# message to give -- a slot the kernel chose, 16 and up, given back,
	# and rung by the card.  A NOT ASKED passes the harness and asks
	# nothing, so the three lines are asked for.
	msix)	harness_ended "$h" &&
		grep -aqE 'irq_claim_test: \[7\] [0-9]+:[0-9]+\.[0-7], which this task owns, accepted a message-signalled interrupt at slot (1[6-9]|2[0-9]|3[01]) ' "$f" &&
		grep -aq 'irq_claim_test: \[8\] giving it back answered success' "$f" &&
		grep -aqE "irq_claim_test: \[12\] told to ring its other causes on entry 0, [0-9]+:[0-9]+\.[0-7]'s MSI-X arrived as slot [0-9]+'s notification" "$f" ;;
	# #679: a board without the 8254 (--no-pit).  The TSC's calibration
	# finds channel 2 never moving and votes without it, and the
	# self-tests that time a window by it say NOT ASKED in its words,
	# where ten of them said WRONG of empty counts.  A NOT ASKED passes
	# the harness and asks nothing, so the calibration's line is asked
	# for, and two of the NOT ASKED: the tick's count, the first to wait,
	# and the probe's device interrupt, which waits on no window of its
	# own and asks the 8254's refusal itself.
	nopit)	harness_ended "$h" &&
		grep -aq 'the TSC against each ruler: 8254 no median' "$f" &&
		grep -aq "NOT ASKED, the 8254's channel 2 did not count when the TSC's calibration read it back -- the tick's count over 200 ms" "$f" &&
		grep -aq "NOT ASKED, the 8254's channel 2 did not count when the TSC's calibration read it back -- a device interrupt through the probe" "$f" &&
		NOTE='the 8254 found missing, its windows not asked' ;;
	# #598: an HPET that can send an FSB message (--hpet fsb) sends it, and
	# while interrupts are remapped takes its pin instead, for the reason
	# it gives: QEMU's tables name no HPET, and its message could not go
	# through an entry of its own.  On q35 under KVM nothing is remapped.
	hpetfsb) harness_ended "$h" &&
		if grep -aq 'interrupt remapping IS ON' "$f"; then
			grep -aq 'not the FSB message: no table names the HPET for interrupt remapping' "$f"
		else
			grep -aqE 'FSB message to cpu [0-9]+ \(APIC id [0-9]+\) on vector 0x[0-9a-f]+; each' "$f"
		fi ;;
	# #659: the boot passed, entries for 32-bit apic ids were built, and
	# irq 0 and the 82574L's MSI-X slot, aimed at a processor other than
	# the boot processor's id 0 -- 0 is 0 in every format -- arrived there
	# and nowhere else (irq_reach_selftest()).  A NOT ASKED would pass the
	# harness and test nothing, so the two lines are asked for -- except on
	# one processor, where the question does not arise and the verdict says
	# NOT ASKED (#779).
	reach) harness_ended "$h" &&
		grep -aq 'entries for 32-bit apic ids' "$f" &&
		{ [ "$(grep -acE 'aimed at apic id [1-9][0-9]* arrived there [1-9][0-9]* times and elsewhere 0 — it reaches the processor its entry names' "$f")" -ge 2 ] ||
		  alone_ok "$n" "$h" "$f" 'where an interrupt arrives: NOT ASKED, one processor'; } ;;
	# #755: entry 49 asks reach's question of the x2APIC mode GRUB left on,
	# and the kept line as well, which is what makes it 49 and not 48: the
	# mode the entries were planned for is the one the kernel found on.
	# Under "harness" a board that remapped nothing passed: the plain Intel
	# engine under KVM, which has no split irqchip.
	keptreach) grep -aq 'local apic in x2APIC mode, kept as the firmware left it' "$f" &&
		judge "$e" reach "$h" "$f" "$a" "$n" ;;
	# #412: -x and -n are honoured, not merely survived.  Where the
	# processor offers PCID -- KVM on omen, OMEGA, GitHub's runners -- entry
	# 50 must run PCID without INVPCID with [1] and [2] on its log, and entry
	# 51 must run without PCID and leave pcid_test NOT ASKED (pcid_judge()).
	# A renamed flag, or a pcid_test that never ran, failed nothing under
	# "harness" (#412's review).
	pcidx) harness_ended "$h" &&
		pcid_judge x "$a" "$f" ;;
	pcidn) harness_ended "$h" &&
		pcid_judge n "$a" "$f" ;;
	# Entry 0, the default: under "harness" a pcid_test that stopped
	# running, or a default that lost INVPCID, failed nothing (the cloud
	# audit of 14/10).
	pcidd) harness_ended "$h" &&
		pcid_judge d "$a" "$f" ;;
	# #666: the boot passed, and with -f the screen drew what came before it.
	early) harness_ended "$h" &&
		grep -aqE 'fbcons: -f: the [1-9][0-9]* lines printed before the screen existed are drawn above: [1-9][0-9]* bytes, [1-9][0-9]* glyphs' "$f" ;;
	# Its verdict line, not any "PASS": a WRONG quotes the log's line, and
	# a line run together with "xfile_test: PASS" passed (#661's review).
	panic2) "$HERE/scripts/double-panic-check.sh" "$f" | grep -q '^double-panic-check: PASS' ||
		alone_ok "$n" "$h" "$f" 'double_panic: NOT ASKED — alone' ;;
	# #702: an orderly halt has every processor that passes the final copy's
	# plain word say a copy, and copies mixed a byte of each in turn passed
	# "harness" in 4 boots of 6 -- garbled-lines.awk rarely finds a name
	# whole in them -- so the copy itself is asked about.
	halted) harness_ended "$h" &&
		"$HERE/scripts/final-copy-check.sh" "$f" | grep -q '^final-copy-check: PASS' ;;
	earlypanic) grep -aq 'panic(cpu 0): early_panic: asked for with -p' "$f" &&
		grep -aq '<x86_64_boot+0x' "$f" &&
		! grep -aq 'trap general protection' "$f" ;;
	# #771: its verdict line, as panic2's -- the panic names the first
	# function that returned, and context_thread_start's nameless one,
	# which a fall-through would have reached, is not in the log.
	startret) "$HERE/scripts/start-return-check.sh" "$f" | grep -q '^start-return-check: PASS' ;;
	# #373: -b restarted the machine for the reason the entry gives it --
	# its deadline, the quiet census, a panic -- and the zone Linux reads
	# back after the restart read back first as ramoops would read it.
	# #1118: and the harness passed the boot, but for restartpanic, whose
	# panic is asked for: a machine that hung after its reset line, cut
	# short by the harness, was passed on that line.
	restart) harness_ended "$h" &&
		grep -aq 'reset: -b: 20 seconds since the scheduler started' "$f" &&
		zone_kept "$f" ;;
	restartcensus) harness_ended "$h" &&
		grep -aq 'quiet_census: -b: the boot is over; restarting the machine' "$f" &&
		zone_kept "$f" ;;
	restartpanic) grep -aq 'panic(cpu 0): early_panic: asked for with -p' "$f" &&
		grep -aq 'panic: -b: restarting the machine in 5 seconds' "$f" &&
		zone_kept "$f" ;;
	# #595: and with reset_hold=, in this order: the census said the
	# machine restarts seventy seconds later, a summary of the TSC watchdog
	# came while it was held, and the hold ended as asked by the TSC -- a
	# hold that ended early or late says WRONG instead.
	restarthold) harness_ended "$h" && LC_ALL=C awk '
		/quiet_census: -b: the boot is over; the machine restarts in 70 seconds, as reset_hold= asks/ { c = 1 }
		c && /UrMach x86-64: the TSC watchdog, [0-9]+ windows: / { w = 1 }
		w && /reset: -b: [0-9]+\.[0-9]+ seconds since the quiet census by the TSC, as reset_hold= asks; restarting the machine/ { r = 1 }
		END { exit !r }' "$f" &&
		zone_kept "$f" ;;
	# #688: -t's panic, on a processor inside a system call while another
	# is held in a task's code, and no trap after it.  halt_cpu() asks the
	# command line for -b on every processor a panic stops, and it was
	# read at the loader's physical address, which a task's CR3 maps to
	# the task's pages or to nothing: each processor inside a task
	# reported a page fault on top of #687's two panics.  Not anchored to
	# the line's start: those reports came out interleaved.  A boot in
	# which no second processor came until -t gave up is one that had not
	# ended after two minutes, and WRONG (#1189).
	#
	# #705: and a boot in which -t did not ask at all, which was five of
	# sixteen on OMEGA under TCG before taskpanic_load made both events
	# certain.  With no -t panic and no trap it is NOT ASKED, not WRONG:
	# the panic missing is no defect by itself, and the note says whether
	# the load ran.  A trap, or a boot that did not reach its end, is still
	# WRONG, and for that.  ⚠️ No parenthesis in a note: ci/job.sh reads a
	# verdict up to the first closing one.
	#
	# #688: the note also says whether -t held a processor, from the line
	# the kernel prints at the first hold (taskpanic_held above), and so does
	# a WRONG with no -t panic.  The harness fails a boot that reached its
	# end with a test unexplained as well as one that did not reach it: a
	# boot whose processor -t held all through it reached its end with
	# io_claim_race [3] WRONG (#602), and this note said it did not.
	taskpanic) if grep -aq 'panic(cpu [0-9]*): task_panic: asked for with -t' "$f"; then
			! grep -aqE 'UrMach x86-64: trap |no handler' "$f" &&
			! taskpanic_gave_up "$f" &&
			{ grep -aq "held in a task's code until the stop" "$f" ||
			  NOTE="NOT ASKED: -t's panic does not say that a processor was held, so whether the stop met a task's space is not known"; }
		elif grep -aqE 'UrMach x86-64: trap |no handler' "$f"; then
			NOTE="no -t panic, and a trap; $(taskpanic_held "$f")"
			false
		elif ! harness_ended "$h"; then
			NOTE="no -t panic, and the harness did not pass the boot; $(taskpanic_held "$f")"
			false
		elif grep -aq 'taskpanic_load: [0-9]* s of load and -t did not ask' "$f"; then
			NOTE="NOT ASKED: taskpanic_load loaded the machine and -t did not ask; $(taskpanic_held "$f")"
		else
			NOTE="NOT ASKED: the boot ended before -t asked, and nothing loaded it; $(taskpanic_held "$f")"
		fi ;;
	# #750: the same panic with the debugger armed, whose log ends at the
	# prompt; what came before it is ddb-report-check.sh's to judge, and its
	# line is the note when it is not a pass.
	ddbreport) if grep -aq 'panic(cpu [0-9]*): task_panic: asked for with -t' "$f"; then
			out=$("$HERE/scripts/ddb-report-check.sh" "$f" clock_event_tick)
			case $out in
			"ddb-report-check: PASS"*) ! taskpanic_gave_up "$f" ;;
			*)	NOTE=$out
				false ;;
			esac
		elif grep -aqE 'UrMach x86-64: trap |no handler' "$f"; then
			NOTE="no -t panic, and a trap"
			false
		elif ! harness_ended "$h"; then
			NOTE="no -t panic, and the harness did not pass the boot"
			false
		else
			NOTE="NOT ASKED: the boot ended before -t asked, so the debugger never opened"
		fi ;;
	# #750: -j, a refused fault on a task's present page.  Its own verdict:
	# the probe prints PASS, WRONG or NOT ASKED, and a boot stopped after its
	# start line is one probe looping on the fault, which the harness's
	# must_report pair already fails.  #1118: and the harness's end beside
	# the PASS -- entry 56 is bootstrap as init with the whole default
	# bundle, and gpu_server's loop of 06/12, which failed entries 22, 46
	# and 49, would have been passed here on the probe's one line.
	refusedfault) out=$(grep -a 'refused_fault_test: \(PASS\|WRONG\|NOT ASKED\)' "$f" | head -n 1)
		case $out in
		*"refused_fault_test: PASS"*)
			harness_ended "$h" ||
				{ NOTE="refused_fault_test passed, and the harness did not pass the boot"; false; } ;;
		"")	NOTE="no refused_fault_test verdict"; false ;;
		*)	NOTE="${out#*refused_fault_test: }"; false ;;
		esac ;;
	# #954: -w, the hand-off's wakee.  Under "harness" a NOT ASKED passed
	# and asked nothing, and since #954 wakee_test says NOT ASKED where its
	# waker left with no bet open, the wakee having run first: what a waker
	# above the wakee, with preemption off, cannot let happen, and what one
	# below it did in each boot of 954-waker-outranked, all four of which
	# the harness passed.  So its PASS is asked for, except on one
	# processor, where the question does not arise and the verdict says
	# NOT ASKED (#779).  The note is the verdict's word, not its line.
	wakee)	out=$(grep -a 'wakee_test: \(PASS\|WRONG\|NOT ASKED\)' "$f" | head -n 1)
		case $out in
		*"wakee_test: PASS"*)
			harness_ended "$h" ;;
		"")	NOTE="no wakee_test verdict"; false ;;
		*)	alone_ok "$n" "$h" "$f" 'wakee_test: NOT ASKED — 1 processor(s)' ||
			{ [ -n "$NOTE" ] || { out=${out#*wakee_test: }; NOTE="wakee_test said ${out%% —*}"; }; false; } ;;
		esac ;;
	# #738: -s, a waiting processor woken, and cross-calls to it.  Its
	# [wait], [call] and [call busy] PASS are asked for.  Its [window] half
	# says NOT ASKED in every kernel without the widen's call site, which
	# holds the processor between its last read and its wait, and [call poll]
	# when the poll was over before the call in every try, as under TCG it
	# can be; neither, nor any half, may say WRONG.  On one processor the test
	# says NOT ASKED and asks nothing.  The note is the verdict's word, not
	# its line.
	idlewake) out=$(grep -a 'idle_wake_test: \(\[wait\] \)\?\(PASS\|WRONG\|NOT ASKED\)' "$f" | head -n 1)
		bad=$(grep -a -o 'idle_\(wake\|queue\)_test: \[[a-z ]*\] WRONG' "$f" | head -n 1)
		case $out in
		*"idle_wake_test: [wait] PASS"*)
			if [ -n "$bad" ]; then
				NOTE="${bad%%: *} said ${bad#*: }"; false
			elif ! grep -a -q 'idle_wake_test: \[call\] PASS' "$f"; then
				NOTE="idle_wake_test said no [call] PASS"; false
			elif ! grep -a -q 'idle_wake_test: \[call busy\] PASS' "$f"; then
				NOTE="idle_wake_test said no [call busy] PASS"; false
			elif ! grep -a -q 'idle_queue_test: \[queue\] PASS' "$f"; then
				NOTE="idle_queue_test said no [queue] PASS"; false
			elif ! grep -a -q 'idle_queue_test: \[requeue\] PASS' "$f"; then
				NOTE="idle_queue_test said no [requeue] PASS"; false
			else
				harness_ended "$h"
			fi ;;
		"")	NOTE="no idle_wake_test verdict"; false ;;
		*)	alone_ok "$n" "$h" "$f" 'idle_wake_test: NOT ASKED — 1 processor(s)' ||
			{ [ -n "$NOTE" ] || { out=${out#*idle_wake_test: }; NOTE="idle_wake_test said ${out%% —*}"; }; false; } ;;
		esac ;;
	# #963: chora on the network card, from chora.conf.  The harness passes a
	# boot whose chora_test answered with nothing unexplained, and the lines
	# #963's boxes are about are asked for here because nothing else asks:
	# bootstrap read chora.conf, the first chora claimed the card, mapped
	# its registers and took an interrupt, and the second chora's claim was
	# refused -- by the kernel, in a line that names each task, and the two
	# names are the same because the name is the device's.  A boot with no
	# card answers NOT ASKED in chora_test and fails here, since this entry
	# exists to ask.
	# #973: and modload_test's count.  The harness waits for a test that
	# said it started; one chora.conf never started says nothing, and only
	# a verdict that asks for its count sees it gone.
	# #977: and the chora on QEMU's edu device, which has MSI and no MSI-X
	# table: edu_probe took its interrupt by message, and drives the device.
	# #978: after a DMA round trip through it, at an address of the kind
	# the boot's translation says; #417: and again within the 28 bits its
	# reach is then declared as, and a buffer within 20 refused (chora_dma).
	# #914: and edu_probe's commands that are slept for (chora_commands).
	# #964: and --testdev, QEMU's pci-testdev, whose module crash_probe dies
	# at its start every time: chora_test's [9] counts the HAL's starts of
	# it up to its limit, and is in chora_test's count.  And no arm of
	# chora_test says NOT ASKED: every arm says a line, one the arms before
	# it ended before among them, and this entry boots every device they
	# ask, so a NOT ASKED is a board, or a line, that changed, and the boot
	# fails, its arms named (the reviews of 24/11: the update's arms could go
	# and nothing here said so; the user, 25/11: this entry exists to ask).
	chora)	harness_ended "$h" &&
		grep -aq 'bootstrap: configuration [^ ]*chora\.conf, as -f asks' "$f" &&
		grep -aqE '@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: claimed ' "$f" &&
		grep -aqE '@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: mapped region 0, ' "$f" &&
		grep -aqE '@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: took an interrupt, ' "$f" &&
		grep -aqE '@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: the claim on .* was refused' "$f" &&
		grep -aqE 'REFUSED to task 0x[0-9a-f]+ \(chora_probe@[^)]*\) .*claimed by task 0x[0-9a-f]+ \(chora_probe@' "$f" &&
		grep -aqE 'edu_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: took an interrupt, message slot [0-9]+, status 0x977' "$f" &&
		grep -aqE 'edu_probe@[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]: edu_probe drives the device' "$f" &&
		chora_commands "$f" &&
		dma=$(chora_dma "$e" "$f") &&
		out=$(grep -aoE 'chora_test: [0-9]+ of [0-9]+ arms passed' "$f" | tail -n 1) &&
		mod=$(grep -aoE 'modload_test: [0-9]+ of [0-9]+ arms passed' "$f" | tail -n 1) &&
		[ -n "$out" ] && [ -n "$mod" ] && NOTE="$out; $mod; DMA round trip at device address $dma" &&
		unasked=$(grep -aoE 'chora_test: \[[0-9]+\] NOT ASKED' "$f" | grep -oE '\[[0-9]+\]' | tr '\n' ' ') &&
		{ [ -z "$unasked" ] || { NOTE="chora_test did not ask ${unasked% }, on a board with every device they ask: $NOTE"; false; }; } ;;
	esac
}

# #373: the zone's check said it reads back as ramoops would read it, nothing
# was dropped, and the reset was written after it -- the FADT's register, or
# 0xcf9 on a board whose FADT has none.  #1118: and it took: "writing ... to
# the FADT's reset register" is said before the write, and a write that did
# nothing is followed by "reset: still running", and 0xcf9, the keyboard
# controller or a triple fault restart the machine all the same -- a restart
# the entry did not ask for, passed on its first line.
zone_kept() {
	grep -aqE 'reset: the zone at 0x[0-9a-f]+ reads back as ramoops would read it: signature, start [0-9]+ and size [1-9][0-9]* as written, the [1-9][0-9]* bytes hashing as written and beginning with the [1-9][0-9]* kept before it existed, 0 dropped' "$1" &&
		grep -aqE '^reset: (writing 0x[0-9a-f]+ to the FADT.s reset register|port 0xcf9, )' "$1" &&
		! grep -aq 'does NOT read back as ramoops would read it' "$1" || return 1
	if grep -aq '^reset: still running' "$1"; then
		NOTE="the reset it wrote did not take: $(grep -a -m1 '^reset: still running' "$1" | tr -d '\r()' | cut -c1-100)"
		return 1
	fi
}

# #1118: status 2 of a run is one not made -- run-x86_64.sh says 2 of nothing
# but a refusal before qemu starts -- but for ush-x86_64.py, whose 2 is also a
# boot that never reached the prompt: that boot ran, its machine answered
# nothing, and it is judged as one, ush's note saying so, where it was said
# "did not run".  The reason a run was not made, or nothing.
not_started() {	# runner log-of-the-harness
	local said
	said=$(grep -av '^ *$' "$2" | tail -n 1 | sed 's/^ *//; s/^run-x86_64.sh: //; s/^ush-x86_64: //')
	case $1:$said in
	ush-x86_64.py:"the boot never reached "*) ;;
	*)	echo "$1 did not start: $said" ;;
	esac
}

# #1118: -J, one judge over a harness's output and a log, and nothing booted --
# so that a judge's answer to a boot the harness FAILED can be asked of a log
# made for it, as harness-lifecycle-check.sh asks run-x86_64.sh's verdict by
# its --judge.  Here, below every function judge() calls.
if [ -n "$JUDGE_KIND" ]; then
	shift $((OPTIND - 1))
	if [ $# -lt 2 ] || [ ! -r "$1" ] || [ ! -r "$2" ]; then
		echo "merge-test: -J $JUDGE_KIND asks for the harness's output and the boot's log, both readable" >&2
		exit 2
	fi
	if judge "${3:-0}" "$JUDGE_KIND" "$1" "$2" "${4:-kvm}" "${5:-$SMP}"; then
		echo "merge-test: -J $JUDGE_KIND -- as it should be${NOTE:+ ($NOTE)}"
		exit 0
	fi
	echo "merge-test: -J $JUDGE_KIND -- WRONG${NOTE:+ ($NOTE)}"
	exit 1
fi

# The stub listens on one port, and a qemu already on it would make every run here refuse to start.
if [ -n "$STUB" ] && ss -ltn 2>/dev/null | grep -q ':1234 '; then
	echo "merge-test: port 1234 is in use, so no run could start with the gdb stub -- free it, or -G to run without" >&2
	exit 2
fi
# #765: the char build -- the build the run was given, and char_server in its
# bundle.  OSFMK_BUILD_CHAR_SERVER stays off in the default bundle, whose boots
# are the ones every earlier measurement was taken on (bootstrap's
# CMakeLists.txt says so), and so char_server, its klog forwarder, COM1's
# handover (#497) and char_test ran only in builds somebody configured by hand:
# none of 3874 merge-test logs kept on pavillion since 01/10 had the forwarder's
# line.  An entry marked @char boots this build instead.
#
# 🔑 Configured here, on every run that has such an entry, from the tree the
# given build was configured from and with every OSFMK_* and UROS_* option of
# its cache -- ablate.sh's configure(), for its reason: a build beside another
# has to be that other build and one difference, or a WRONG in it says nothing
# of which.  A cache left from an earlier run takes the options anew.  Built
# here too, before any boot, so that a build that fails or warns is said once,
# with its log, and not as a boot that did not run.  A count of warnings means
# something only of a build from nothing, which the first run here is.
#
# #952: the ush build is the char build and one more option, UROS_BUNDLE_USH:
# its bundle boots to ush on the serial line, and an entry marked @ush is not
# booted by run-x86_64.sh but typed at by scripts/ush-x86_64.py -- the one run
# that goes through a controlling terminal, which no other entry here had.
# Both are made by side_build(), so that what one is configured with the other
# is too, but for the options it names.
MAIN_BUILD=${UROS_BUILD_DIR:-$HERE/uros/build-x86_64}
CHAR_BUILD=$MAIN_BUILD-char
CHAR_REFUSED=""
USH_BUILD=$MAIN_BUILD-ush
USH_REFUSED=""
SIDE_REFUSED=""
side_build() {	# directory word what-it-turns-on -Doption...
	local dir=$1 word=$2 what=$3 cache=$MAIN_BUILD/CMakeCache.txt
	local src gen bt l n rest t v w o fresh=0 opts=() own=() named=" "
	shift 3
	own=("$@")
	for o in "${own[@]}"; do
		o=${o#-D}
		named="$named${o%%[:=]*} "
	done
	SIDE_REFUSED=""
	if [ ! -r "$cache" ]; then
		SIDE_REFUSED="$MAIN_BUILD has no CMakeCache.txt to take the $word build's options from"
		return
	fi
	src=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$cache")
	gen=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "$cache")
	bt=$(sed -n 's/^CMAKE_BUILD_TYPE:STRING=//p' "$cache")
	while IFS= read -r l; do
		n=${l%%:*}
		rest=${l#*:}
		t=${rest%%=*}
		v=${rest#*=}
		[[ "$named" == *" $n "* ]] && continue
		opts+=("-D$n:$t=$v")
	done < <(grep -E '^(OSFMK|UROS)_[A-Z0-9_]*:(BOOL|STRING|UNINITIALIZED)=' "$cache" | grep -v '_LAST:')
	[ -f "$dir/build.ninja" ] || fresh=1
	if ! cmake -S "$src" -B "$dir" -G "$gen" -DCMAKE_BUILD_TYPE="$bt" "${opts[@]}" \
		"${own[@]}" > "$OUT/$word-build-configure.log" 2>&1; then
		SIDE_REFUSED="the $word build did not configure: $OUT/$word-build-configure.log"
		return
	fi
	if ! LC_ALL=C ninja -C "$dir" mach_kernel boot_probe name_server_bin \
		bootstrap_server bootstrap_bundle > "$OUT/$word-build.log" 2>&1; then
		SIDE_REFUSED="the $word build failed: $OUT/$word-build.log"
		return
	fi
	w=$(grep -c 'warning:' "$OUT/$word-build.log")
	if [ "$w" != 0 ]; then
		SIDE_REFUSED="the $word build has $w warning(s), and the build it is made from none: $OUT/$word-build.log"
		return
	fi
	if [ $fresh = 1 ]; then
		echo "merge-test: $word build $dir, from $src with ${#opts[@]} options of $MAIN_BUILD and $what on: built from nothing, 0 warnings"
	else
		echo "merge-test: $word build $dir, from $src with ${#opts[@]} options of $MAIN_BUILD and $what on: rebuilt, so its 0 warnings cover only what it recompiled"
	fi
}
# Whether an entry this run makes is marked @$1.
marked() {
	grep -E '^[0-9]+ ' <<< "$ENTRIES" | while read -r e v opt cpus; do
		[ -z "$ONLY" ] || [[ "$ONLY" == *" $e "* ]] || continue
		[[ " ${opt//_/ } " == *" @$1 "* ]] && echo yes
	done | grep -q yes
}
# #951: and a run asked to stop builds no side build it will not boot.
if [ -z "$STOP" ] && marked char; then
	side_build "$CHAR_BUILD" char char_server -DOSFMK_BUILD_CHAR_SERVER=ON
	CHAR_REFUSED=$SIDE_REFUSED
	[ -z "$CHAR_REFUSED" ] || echo "merge-test: $CHAR_REFUSED -- the entries marked @char are WRONG, not run" >&2
fi
if [ -z "$STOP" ] && marked ush; then
	side_build "$USH_BUILD" ush "char_server and the ush bundle" \
		-DOSFMK_BUILD_CHAR_SERVER=ON -DUROS_BUNDLE_USH=ON
	USH_REFUSED=$SIDE_REFUSED
	[ -z "$USH_REFUSED" ] || echo "merge-test: $USH_REFUSED -- the entries marked @ush are WRONG, not run" >&2
fi
echo "merge-test: tree $(git -C "$HERE" describe --always --dirty), build ${UROS_BUILD_DIR:-default}, accelerators: $ACCS, -smp $SMP${ONLY:+, only entries$ONLY}${STUB:+, gdb stub on every run}"
echo "$SKIPPED" | sed '/^$/d; s/^/merge-test: not run -- /'
[ ${#SAME[@]} -eq 0 ] || printf 'merge-test: booted once -- %s (#776)\n' "${SAME[@]}"
# #951: the boots made so far, of all the run plans, for the line a stopped
# run ends with.
MADE=0
PLANNED=$(( ${#PLAN[@]} * $(wc -w <<< "$ACCS") ))
STOPPED_AT=""
for boot in "${PLAN[@]}"; do
	IFS=$'\x1f' read -r e v opt n <<< "$boot"
	# #765: @char is the merge test's, not run-x86_64.sh's: it picks the
	# build.  The options are shown and named with it -- ci/job.sh finds a
	# boot's log by the name it rebuilds from the verdict line's options.
	shown=$opt
	build=""
	side=""
	refused=""
	if [[ " $opt " == *" @char "* ]]; then
		build=$CHAR_BUILD
		side=char
		refused=$CHAR_REFUSED
		opt=$(echo " $opt " | sed 's/ @char / /; s/^ *//; s/ *$//')
	elif [[ " $opt " == *" @ush "* ]]; then
		build=$USH_BUILD
		side=ush
		refused=$USH_REFUSED
		opt=$(echo " $opt " | sed 's/ @ush / /; s/^ *//; s/ *$//')
	fi
	for a in $ACCS; do
		# #951: asked to stop between two boots, it starts no other.
		if [ -n "$STOP" ]; then
			STOPPED_AT="before boot $((MADE + 1)) of $PLANNED"
			break 2
		fi
		MADE=$((MADE + 1))
		budget=1200
		k=""
		# ush-x86_64.py's wait for each line a command prints (#952).
		wait=300
		[ $a = kvm ] && { budget=600; k="--kvm"; wait=120; }
		tag=$(boot_name "$e" "$a" "$n" "$shown")
		h="$OUT/$tag.log"
		f="$OUT/$tag-full.log"
		# #694: a boot's logs go before it.  run-x86_64.sh starts the full
		# log only once it holds the lock, so a run that did not start left
		# the last run's here, and the judges that read only the full log --
		# stop13, ioapic, msirace, panic2, earlypanic, restart* -- passed on
		# a boot that never happened.
		rm -f "$h" "$f" "$f.walk.txt" "$f.lapic.txt"	# #1061
		if [ -n "$refused" ]; then
			verdict_line "$e" "$a" "$n" "$shown" WRONG "did not run, the $side build: $refused" "$h"
			echo "$refused" > "$h"
			WRONG=$((WRONG + 1))
			continue
		fi
		rc=0
		runner=run-x86_64.sh
		[ "$side" = ush ] && runner=ush-x86_64.py
		# #952: an @ush entry is typed at, not judged by the harness:
		# ush-x86_64.py boots the ush build, waits for the prompt and the
		# root disk, and types its commands.  Its exit statuses are the
		# harness's -- 0, 1, and 2 for a run it could not make -- and the
		# line it carried is the full log.
		# #951: a job waited for, so that a SIGTERM's trap runs during the
		# boot and passes the signal on; its standard input named, which an
		# asynchronous command would otherwise have from /dev/null, and
		# SIGINT and SIGQUIT given back, which it would otherwise start
		# with ignored, out of a shell's reach to trap again: a Ctrl-C is
		# run-x86_64.sh's to stop at, as it was in the foreground (#801).  A
		# SIGTERM that came before $BOOT was set is passed on here.
		started=$SECONDS
		( cd "$HERE" || exit 2
		  [ -z "$build" ] || export UROS_BUILD_DIR=$build
		  if [ "$side" = ush ]; then
			exec env --default-signal=INT,QUIT ./scripts/ush-x86_64.py --build "$build" $k \
				--entry "$e" --smp "$n" --budget "$budget" --wait "$wait" --log "$f"
		  fi
		  UROS_X86_64_LOG="$f" exec env --default-signal=INT,QUIT ./scripts/run-x86_64.sh $k $opt --entry "$e" $budget -smp "$n" $STUB ) > "$h" 2>&1 <&0 &
		BOOT=$!
		[ -z "$STOP" ] || kill -TERM "$BOOT" 2>/dev/null
		wait "$BOOT" || rc=$?
		# A SIGTERM during the wait ran the trap and ended the wait at once,
		# with 143 whatever the boot did: the boot's own status is the next
		# wait's, once it has stopped.
		if [ -n "$STOP" ] && [ $rc -gt 128 ]; then
			rc=0
			wait "$BOOT" || rc=$?
		fi
		BOOT=""
		# Stopped by the signal, the boot is said to be, and judged no
		# further; one that ended by itself first is judged as any other,
		# and the run stops before the next.
		if [ -n "$STOP" ] && [ $rc -gt 128 ]; then
			verdict_line "$e" "$a" "$n" "$shown" stopped "SIG$STOP $((SECONDS - started)) s into the boot, which then ended with status $rc" "$h"
			STOPPED_AT="at boot $MADE of $PLANNED"
			break 2
		fi
		# A run not made is WRONG, and says which: not started (2), qemu
		# never ran or said nothing (3), stopped by a signal (above 128) --
		# the statuses ablate.sh reads the same way -- or no full log
		# written, whatever the status.  ci/job.sh knows such a boot by the
		# words "did not run, " and names its harness log, the only one.
		notrun=""
		case $rc in
		2)	notrun=$(not_started "$runner" "$h")
			[ -n "$notrun" ] || [ -e "$f" ] || notrun="no full log was written" ;;
		3)	notrun="qemu never ran, or said nothing" ;;
		129|1[3-9][0-9]|2[0-5][0-9])
			notrun="$runner was stopped by SIG$(kill -l $((rc - 128)) 2>/dev/null || echo $((rc - 128)))" ;;
		*)	[ -e "$f" ] || notrun="no full log was written" ;;
		esac
		if [ -n "$notrun" ]; then
			verdict_line "$e" "$a" "$n" "$shown" WRONG "did not run, status $rc: $notrun" "$h"
			WRONG=$((WRONG + 1))
			continue
		fi
		# #661: and no line the screen cannot draw, whoever judges the
		# entry.  Asked of the full log itself: the harness names one as
		# NO GLYPH only where its verdict gets that far, which neither an
		# entry that panics before setup_main (40, 44) nor a run cut short
		# reaches, and only the judges that ask for its verdict read it --
		# so a panic or a restart passed with an undrawable line in
		# exactly the messages a machine with no serial port needs most
		# (#661's review, two rounds).  A check that cannot run is said as
		# such.  For an entry its judge passed, what it found goes into the
		# log the verdict points at -- which for 40 and 44 the harness's own
		# verdict never reached -- and before the verdict, on which
		# ci/job.sh copies that log.
		ng_rc=0
		ng=$("$HERE/scripts/fbcons-no-glyph.py" "$f") || ng_rc=$?
		# #1018: where the kernel's log lost bytes on the way to the wire,
		# as the harness reads it: said in the note whatever the verdict,
		# and the boot counted, passed or failed.
		lost=$(klog_lost "$f")
		lost_said=${lost:+"the kernel's log lost $lost on the way to the wire #1018"}
		unseen_said="the kernel's log lost bytes on the way to the wire #1018"
		lost_as=""
		if ! judge "$e" "$v" "$h" "$f" "$a" "$n"; then
			verdict_line "$e" "$a" "$n" "$shown" WRONG "$v${NOTE:+: $NOTE}${lost_said:+; $lost_said}" "$h"
			WRONG=$((WRONG + 1))
			lost_as=WRONG
		elif [ $ng_rc -ne 0 ]; then
			# One line, the last, which says why: ci/job.sh reads the
			# verdict a line at a time.
			why=$(printf '%s\n' "$ng" | tail -n 1)
			[ -n "$why" ] || why="nothing said on its output"
			printf 'NO GLYPH (#661): the check could not run (exit %s): %s\n' "$ng_rc" "$why" >> "$h"
			verdict_line "$e" "$a" "$n" "$shown" WRONG "the no-glyph check could not run: $why${lost_said:+; $lost_said}" "$h"
			WRONG=$((WRONG + 1))
			lost_as=WRONG
		elif [ -n "$ng" ]; then
			printf '%s\n' "$ng" | sed 's/^/NO GLYPH (#661): line /' >> "$h"
			verdict_line "$e" "$a" "$n" "$shown" WRONG "no glyph${lost_said:+; $lost_said}" "$h"
			WRONG=$((WRONG + 1))
			lost_as=WRONG
		else
			# #742: said in the row as well, which ci/job.sh writes from
			# this line.
			if grep -aq 'the debug registers came back' "$f"; then
				NOTE="${NOTE:+$NOTE; }#742: the debug registers came back"
				CAMEBACK=$((CAMEBACK + 1))
				CAMEBACK_WHERE="$CAMEBACK_WHERE, entry $e $a -smp $n${shown:+ ($shown)}"
			fi
			# #1018: passed on the harness's NOT SEEN WHOLE -- its own
			# word, whatever this reading of the log counted -- said
			# after the note, whose NOT ASKED is read off its start.
			if grep -aq 'NOT SEEN WHOLE: reached the end' "$h"; then
				NOTE="${NOTE:+$NOTE; }NOT SEEN WHOLE: ${lost_said:-$unseen_said}"
				UNSEEN=$((UNSEEN + 1))
				lost_as="not seen whole"
			elif [ -n "$lost" ]; then
				NOTE="${NOTE:+$NOTE; }$lost_said"
				lost_as="as it should be"
			fi
			verdict_line "$e" "$a" "$n" "$shown" "as it should be" "$v${NOTE:+: $NOTE}"
			case $NOTE in
			"NOT ASKED"*)
				UNASKED=$((UNASKED + 1))
				UNASKED_WHERE="$UNASKED_WHERE, entry $e $a -smp $n${shown:+ ($shown)}" ;;
			esac
		fi
		if [ -n "$lost" ] || [ "$lost_as" = "not seen whole" ]; then
			# A boot not asked and not seen whole is counted in both,
			# and said so here.
			case $NOTE in
			"NOT ASKED"*) lost_as="$lost_as, and among the not asked" ;;
			esac
			LOST=$((LOST + 1))
			LOST_WHERE="$LOST_WHERE, entry $e $a -smp $n${shown:+ ($shown)} $lost_as"
		fi
	done
done
# #1094: the fixed boots this run made, a stopped run's too, read against every
# patch's Expect; its lines said as they come, its counts beside the totals.
fixed_expects "$OUT"
FIXED=$?
# #951: a stopped run says where it stopped, and prints the totals of the boots
# it made as a whole run does.
if [ -n "$STOP" ]; then
	echo "merge-test: stopped by SIG$STOP ${STOPPED_AT:-after its last boot, $MADE of $PLANNED}"
fi
# ⚠️ Before the total and in a shape of its own: ci/job.sh reads the run's end
# as exactly "merge-test: N wrong".
echo "merge-test: $CAMEBACK where the debug registers came back (#742)${CAMEBACK_WHERE:+:${CAMEBACK_WHERE#,}}"
echo "merge-test: $UNASKED not asked${UNASKED_WHERE:+:${UNASKED_WHERE#,}}"
echo "merge-test: $LOST whose kernel log lost bytes on the way to the wire, $UNSEEN of them not seen whole (#1018)${LOST_WHERE:+:${LOST_WHERE#,}}"
# #769: said again here, beside the totals a reader looks at, and outside the
# total: ci/job.sh counts that as the entries' WRONG lines, and asks the
# patches itself.  #975: the sweep's plan, the same way.
echo "$PATCHES_SAID"
echo "$SWEEP_SAID"
echo "$FIXED_SAID"
# #1118: and #839's, which the exit counts as UNWORDED: without it a run
# could end "0 wrong" and exit 1, its reason at the top of the log alone.
echo "$WORDS_SAID"
echo "$PAIRS_SAID"
echo "merge-test: $WRONG wrong"
# #951: and a stopped run dies of the signal, as run-x86_64.sh does, so that
# whoever sent it sees it obeyed.
if [ -n "$STOP" ]; then
	trap - TERM
	kill -TERM $$
fi
# #782: whether, not how many -- see the header.
[ $((WRONG + ROTTEN + UNSWEPT + UNWORDED + UNPAIRED + FIXED)) -eq 0 ] || exit 1
exit 0
