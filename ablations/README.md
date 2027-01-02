# Ablations

A fix is verified by taking it out: with the fix gone, the test written for it must fail, and fail in the way the defect fails. This directory holds the fixes taken out, one patch each. The kernel holds only the fix and its test.

They used to live in the kernel, as `UROS_ABLATE_*` and `UROS_WIDEN_*` CMake options and `#if` blocks. By the epic at `6e647c11` there were 83 options and 342 places in 56 kernel files. The code grew with every fix, and an ablated branch was compiled only when its option was on, so nothing noticed when one stopped meaning what it once meant.

A patch here can rot too, but not silently: once it no longer applies, `scripts/ablate.sh` stops and says so. That is the moment to look at the test again.

## Two kinds

- **ablation**: brings back the defect. It is usually the reverse of the fix's code and nothing more: no comments, no test, and nothing a test still uses (a counter, for example).
- **widen**: makes a race window wide enough to be met on demand. It is a spin at the point the race needs, plus whatever arms it in the test. It is applied before the ablation, and alone for the fixed arm of an alternated run: the fix must hold with the window wide open.

## The header

Lines before the first `diff --git` are a header; `git apply` skips them.

```
Kind: ablation
Issue: #642
Takes out: what the fix did, in one line
Run: --entry 25 600 -smp 4
Expect: <thread_doswapin\+0x
```

- `Over:` names a patch in the same directory that this one is applied over, one per line: a widen it needs to mean anything, a probe it extends, or a patch its diff is written over. `scripts/ablate.sh` applies the bases first, theirs before them, each once, and says so when the command line did not name them. An ablation whose `Expect:` matches the fixed tree too unless its widen is applied would otherwise report CAUGHT on every boot, fixed or not (#659). A base that is itself an ablation is in the fixed arm, as a widen is, and brings that arm in when `--ab` was not given: the patch is then the one difference between the two. The harness fails such a fixed boot for the base's defect, and it passes when the line is one that the base's own `Expect:` names; an `Expect:` that matches that line too fails it. `558-pvlock.patch` read CAUGHT in every sweep for five weeks by the panic its base ends each boot with, and what it takes out was never asked (#1119).
- `Fixed without:` leaves such a base out of the fixed arm, and says why, `Fixed without: BASE.patch -- WHY`: a base that ends the boot before anything else can be asked of it.
- `Takes out:` (an ablation) or `Holds open:` (a widen patch) says in one line what the patch does.
- `Run:` is what `scripts/run-x86_64.sh` is given after the accelerator. One that does not begin with an option is written for a person, as the i386 patches' are, "i386 -- scripts/suite-i386.sh -r bundle-kvm-4": `scripts/ablate.sh` refuses it at its plan, unless it is given arguments after `--`, and `scripts/ci/job.sh --sweep all` leaves the patch out and names it (#975).
- `Expect:` is an extended regular expression, matched line by line against the run's serial log and against what the run printed, with each line the console cut in two at byte 256 rejoined, as the harness reads it (`scripts/ablate-match.sh`): read raw, a WRONG line another writer had cut read NOT CAUGHT (#943). The harness's verdict -- `still waiting for:`, `NOTHING ARRIVED for` -- is only in what `run-x86_64.sh` printed: read in the log alone, an Expect naming it was NOT CAUGHT whatever the tree did, and 526-idle-restores could never be caught (#1102). There may be several, each on a line of its own that starts with `Expect:`, and any one match means the test caught the defect. Every header line starts with its key: `scripts/ablate.sh` refuses a patch whose header has a line without one, because nothing would read it -- a second expectation written as a bare line under the first was dropped, and an ablation whose four boots all stopped on it was reported NOT CAUGHT (#935). Expectations are read only from the ablation patches given on the command line, not from the bases `Over:` brings in: a base that is itself an ablation would otherwise catch the run on its own.
- `Premise:` is an extended regular expression that each fixed boot's log, read as for `Expect:`, must match for the ablated arm to be asked at all: what a widen holds open, or what the catch stands on, such as a window of time the test must still have. There may be several, each on a line of its own, and every one must match. They are read from every patch of the run, the bases too, and a premise brings in a fixed boot beside each ablated one when `--ab` was not given. A fixed boot that does not show its premise, in its serial log or in what its run printed, is said to be without it, not passed; an ablated boot beside it that is not caught is said not askable; and `ablate.sh` exits 4 when nothing else was wrong. A fixed boot that its harness failed is FAILED all the same, with the premise it lacks said beside that: a tree that falls inside the window a widen holds, before the widen's own line, is a tree that fails (#1119). For a `Screen:` patch it is read in the boot's serial log as well, which is where a test says what it drew, and a `^` before the text is what makes it that log's: what `fbcons-readback.py` prints quotes each text it was asked for, there or not, so a premise that is no more than such a text is refused. A patch that needs none says why, on a line of its own, `Premise: none -- WHY`: a window its hold opens on every boot that drives the path, a condition it puts in place, a run ablate.sh does not boot. That line is no expression, nothing is read off a boot for it, and it stands alone: a patch that says it needs none and gives one is refused. Without it, a catch whose ground was taken away elsewhere read NOT CAUGHT as if its defect hid: 922-wait-whole-arm, after a sleep of 10 ms came to last 20 and the window of musl_test [22] with it (#1009, #1010).
- `Tries:` is a number of boots, on an ablation whose catch is a race one boot does not always reach: each ask boots the ablated arm until a boot is caught, that many at most, and the ask is caught if one was. A boot that missed with tries still to come is a `MISSED TRY` in `ablate.csv`, not a miss; an ask none of whose tries was caught is `NOT CAUGHT`, or not askable when a try could not be asked. With the fixed arm, every try is a pair, its fixed boot judged as any. `--boots` then counts asks, a run takes the largest `Tries:` of its ablations, and `ablate.sh`'s plan says the boots as a range, "N to M in all", which `scripts/ci/job.sh` waits for, so a sweep asks the patch as its catch needs. Give the number the catch's rate wants, and say the rate in a `Note:`: 924-wake-after-the-lock was caught in 4 of 6 boots on OMEGA, so 4 tries miss it about once in 80 asks, where a sweep's one boot missed it one time in three (#986).
- `Measure:` replaces `Expect:` in an ablation that no test catches, because it brings back a cost rather than a defect. It names the number that must move. `ablate.sh` checks that such a patch applies, but does not judge a run with it: the bench is read by hand, against the same tree without the patch.
- `Accel:` names the accelerators, `tcg`, `kvm` or both, the patch can show anything under. `scripts/ablate.sh` boots only those of the ones asked for, says so, and refuses a command line that leaves none; `scripts/ci/job.sh` counts the boots it waits for from ablate.sh's plan. Under KVM's full irqchip QEMU's plain `intel-iommu` remaps nothing, and the pauses of `fbcons-readback.py` restart KVM's in-kernel 8254 (#659, #661).
- `Host:` names a kind of host the patch can be caught on, under QEMU: `amd` or `intel`, where only that maker's KVM shows the defect; `slow`, every core held at 1.6 GHz or under; `physical`, a host that is no guest itself, for a boot whose `-overcommit cpu-pm=on` leaves the guest its HLT and MWAIT, which stopped the KVM of GitHub's Intel runners (#1184). There may be several, each on a line of its own, and the host must be all of them. `scripts/ablate.sh` refuses the patch on any other host, and `scripts/ci/job.sh --sweep all` leaves it out and names it. `Machine:` names the machine whose metal alone can judge the patch, and refuses it under QEMU everywhere (#804).
- `Screen:` lines boot each arm with `scripts/fbcons-readback.py` instead of `run-x86_64.sh`, one argument of that script per line, written as `--option=value` so that nothing needs quoting. `Expect:` is then matched against what the script printed, and `Run:` is not needed. A run's `Screen:` lines are one command line, so one patch of the run has them, as with `Script:` below. This is how a test is caught where there is no serial log to read, on a machine with no UART (`--no-uart`, #670):

```
Screen: --no-uart
Screen: --entry=41
Screen: --wait-for=serial port's own receiver
Screen: --expect=NOT ASKED, no UART answers at COM1
Expect: not on screen \| NOT ASKED, no UART answers at COM1
```

- `Script:` lines run each arm with a script of the arm's own tree instead: the first line is the script's path in the tree, each line after it one argument. The script is given the arm's build in `UROS_BUILD_DIR`, and `--kvm` under KVM or `--tcg` under TCG; its exit status 2 is a run it could not make, and its 4, with a line that ends in `-- NOT ASKED`, a run none of whose checks was WRONG and one of which was not asked: neither a pass nor a miss, unless a `Premise:` names the check the catch stands on and the fixed boot shows it (#1010). A run's `Script:` lines are one command, so one patch of the run has them: a widen leaves them to the ablations over it, as `958-widen-ready-first.patch` does, or has them for ablations that have none, as `1009-widen-uart-writer-held.patch` does. `scripts/ablate.sh` takes the lines of every patch, a base's first, and refuses a run, or a `--check`, where two patches have them: with the same line in `1165-widen-shell-gives-terminal-late.patch` and in each ablation over it, `ush-x86_64.py` was handed its own path as an argument and refused to run, and three widens had `merge-test-x86_64.sh`'s whole line beside their ablations', which its `getopts` hid by stopping at the second copy (#1165). `Expect:` is matched against what it printed, and against the log of a boot it made through `run-x86_64.sh`. This is how a test is caught when it is about what one run leaves behind, which that run's log cannot show (#618):

```
Script: scripts/harness-lifecycle-check.sh
Script: --only
Script: signals
Expect: lifecycle: signal [A-Z]+: .*STILL RUNNING
```

- `Option:` lines are CMake options, one `-D` each, that every arm's build takes after the main build's configuration: for a test that only a build with something more boots. Both arms take them, so the patch is still the one difference between the two. This is how gpu_server's tests are caught, on entry 74, which only a build with gpu_server has (#970), and how `scripts/ush-x86_64.py` and `scripts/ps2-input-x86_64.py` get a build with the bundle they type at. A script that needs options says them in a line of its own that begins with `Needs:`, and `scripts/ablate.sh` refuses a run, or a `--check`, of a patch that runs it without an `Option:` line for each, since both arms would boot a bundle the script cannot drive (#988):

```
Option: -DOSFMK_BUILD_GPU_SERVER=ON
Run: --entry 74 300 -smp 4
```

## Running one

```
scripts/ablate.sh ablations/642-direct-swapin.patch
scripts/ablate.sh --ab --boots 5 --accel tcg,kvm ablations/642-direct-swapin.patch
scripts/ablate.sh --check ablations/*.patch
scripts/ablate.sh --plan --ab --boots 5 --accel tcg,kvm ablations/642-direct-swapin.patch
```

The first two and the last apply `642-widen-swap.patch` too, because `642-direct-swapin.patch` goes over it. `--check` asks each patch on its own, over its bases: patches given together are not stacked, since unrelated ones may touch the same lines.

`--plan` says what the same command without it would build and boot, and refuses what it would refuse, building nothing. The campaign on GitHub asks it before a run that takes fixes out starts on twenty runners (#656).

Each run takes place in a worktree under `$UROS_ABLATE_DIR` (default `~/uros-tests/ablations`). The build there is configured with the options of `$UROS_ABLATE_REF_BUILD` (default `$UROS_BUILD_DIR` if it is set, otherwise `uros/build-x86_64`), and with those that its patches' `Option:` lines name, which are taken over them. A reference build whose cache disagrees with a value that `uros/cmake/presets/x86_64.cmake` names, and that no `Option:` line does, is refused (3): among them are the kernel's flavour and the bundle with `ipc_bench` alone (#1116). Each arm boots the build of its own worktree, whatever `UROS_BUILD_DIR` the caller exported. Every boot adds one line to `ablate.csv` in the same directory: tree, patches, arm, accelerator, the clock and power source the harness recorded, its exit status, and the verdict.

`--ab` alternates each boot of the ablated tree with one of the fixed tree, which has the widen patches, and an ablation that the patch goes over, but not the patch. The ablated arm must be CAUGHT and the fixed arm must pass. The line that each catch stands on is printed under it, and one in a boot that the harness passed is said to be so: a line of a good boot catches nothing (#1119).

An ablated boot is stopped at the first line an `Expect:` matches, and is CAUGHT there: that line is the whole of its verdict. A boot its defect leaves waiting used to run on to the limit of silence of its `Run:` line, ten minutes and more. Its line in `ablate.csv` has `stopped at its line` in place of the harness's exit status, and no clock or power source, which the harness writes as a run ends. The fixed tree's boots run to their end, and so does an ablated boot that nothing catches. So does a caught boot of a `Screen:`, `Script:` or `Measure:` patch, or of a run with a patch that changes `scripts/`, since the stop goes through the arm's own `run-x86_64.sh`. `--whole` lets every ablated boot run to its end, to read what else the ablation breaks (#980).

## Making one

Commit the fix first. Then:

```
scripts/ablate.sh --make <fix-commit> <path>... > ablations/<issue>-<what>.patch
```

This writes the reverse of the commit's changes to those paths, under a header to fill in. Trim it down to the code that brings the defect back, then check that it does: the ablated run must be CAUGHT, and the fixed run must pass.
