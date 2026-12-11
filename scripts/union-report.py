#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# union-report.py -- what a union's giro and merge test found, said once,
# from the rows the machines keep (#1056).
#
# A union is merged one branch at a time, and each merge used to end with the
# union's two sentences, copied by hand from the outputs: "In the union ... at
# C, tree T, over B, with ...: ... were each caught 4 of 4 under TCG and KVM
# on OMEGA, the fixed tree passing 4 of 4; the i386 suite 8 of 8 on omen; all
# N ablations applying." and "Merge test at C on GitHub's runners, run R,
# ...".  The seventeen merges of 30/11 carried the same 264 words of the merge
# test each.  Every number in them is in a row: scripts/ablate.sh keeps one
# per boot in ~/uros-tests/ablations/ablate.csv on the machine that ran it,
# scripts/suite-i386.sh one per run in ~/uros-tests/suite-i386.csv, and
# scripts/ci/pull-results.sh brings a campaign's rows into
# ~/uros-tests/ci-campaign.csv (#653).  This says the sentences from the
# rows, once, for the merge of the union's last branch; the other merges
# point to it.
#
# From git: the union's branch and tree, and down its first parents its
# merges, each of a feature/N-... branch, to the first commit the epic holds,
# its base.  From the ablate.csv rows whose base is the union: each boot's
# patches, arm, accelerator, machine and verdict.  An ablation booted over
# the patches its Over: lines name is said "P, over W", and ablations whose
# counts, accelerators and machines are the same are said together.  From the
# suite-i386.csv rows of the union: the runs that passed, of those run, on
# each machine.  How many of the tree's ablations apply is asked of the
# tree's own scripts/ablate.sh --check-all, so that tree has to be the
# union's: this script's own, or the one --tree names.  With --run R, from
# R's rows of ci-campaign.csv: the jobs, the processor counts and the
# accelerators, and the boots, as they should be and wrong.  What a wrong
# boot was stays a person's to say, after the sentence's colon: each one is
# listed below the sentences, with the log the import kept.
#
# A machine is said by its hostname, or by the name a line "HOST NAME" of
# ~/uros-tests/host-names gives it (--names): the hostnames of the machines
# need not be in the repo.
#
# Usage:
#   union-report.py [--tree DIR] [--epic REF] [--branch NAME] [--this N]
#                   [--ablate-csv CSV]... [--suite-csv CSV]... [--run R]
#                   [--campaign-csv CSV] [--names FILE] [--no-check] UNION
#
#   UNION               the union's commit
#   --tree DIR          a tree at the union, whose ablate.sh and ablations/
#                       are asked which ablations apply (default: the tree
#                       this script is in)
#   --epic REF          where the union's first parents end (default
#                       origin/epic/v0.3.0-x86-64)
#   --branch NAME       the union's name (default: a branch at UNION whose
#                       name has unione or union in it)
#   --this N            the sentences are for #N's merge, and name the
#                       union's other issues, "with" them
#   --ablate-csv CSV    an ablate.csv, one per machine; again for each
#                       (default ~/uros-tests/ablations/ablate.csv)
#   --suite-csv CSV     a suite-i386.csv, one per machine; again for each
#                       (default ~/uros-tests/suite-i386.csv, if it is there)
#   --run R             the merge test's run on GitHub
#   --campaign-csv CSV  where R's rows are (default ~/uros-tests/ci-campaign.csv)
#   --names FILE        "HOST NAME" lines (default ~/uros-tests/host-names,
#                       if it is there)
#   --no-check          do not ask which ablations apply
#
# Exit status: 0 said · 1 said, and something it stands on is missing or
# does not add up: no ablation booted over the union, a run with no rows or
# rows of another tree, an ablation that no longer applies, a merge of no
# feature/N- branch · 2 the command line is wrong, a file cannot be read,
# UNION is no union over the epic, or the tree asked is not the union's.

import os
import re
import subprocess
import sys

NAME = "union-report"
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = HERE
ACCEL_ORDER = {"tcg": 0, "kvm": 1}


def die(msg):
    print(NAME + ": " + msg, file=sys.stderr)
    sys.exit(2)


def git(*args):
    r = subprocess.run(["git", "-C", REPO] + list(args), capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def and_list(items):
    items = list(items)
    if len(items) <= 1:
        return "".join(items)
    return ", ".join(items[:-1]) + " and " + items[-1]


def accels_said(accels):
    return and_list(a.upper() for a in sorted(accels, key=lambda a: (ACCEL_ORDER.get(a, 9), a)))


def rows_of(path, columns):
    """The rows of a CSV that ablate.sh, suite-i386.sh or job.sh wrote, split on
    every comma as job.sh and pull-results.sh split them (#659): the header and
    the rows with fewer columns than it are left out."""
    try:
        f = open(path, encoding="utf-8", errors="replace")
    except OSError as e:
        die("cannot read %s: %s" % (path, e))
    with f:
        for line in f:
            col = line.rstrip("\n").split(",")
            if col[0] == "date" or len(col) < columns:
                continue
            yield col


def verdict_of(col):
    """A ci-campaign.csv row's verdict: the columns between opt and log, a
    note after the verdict being free to hold a comma."""
    return ",".join(col[12:-1])


def patch_header(union, name):
    """The keyed lines of ablations/NAME.patch as the union has it: everything
    before the first `diff --git', which git apply skips."""
    text = git("show", "%s:ablations/%s.patch" % (union, name))
    fields = {}
    for line in (text or "").splitlines():
        if line.startswith("diff --git "):
            break
        key, sep, value = line.partition(":")
        if sep and " " not in key.strip():
            fields.setdefault(key.strip(), []).append(value.strip())
    return fields


def main(argv):
    global REPO
    opts = {"--tree": None, "--epic": "origin/epic/v0.3.0-x86-64", "--branch": None, "--this": None,
            "--run": None, "--campaign-csv": os.path.expanduser("~/uros-tests/ci-campaign.csv"),
            "--names": None}
    ablate_csvs, suite_csvs, check, union = [], [], True, None
    usage = ("usage: union-report.py [--tree DIR] [--epic REF] [--branch NAME] [--this N] "
             "[--ablate-csv CSV]... [--suite-csv CSV]... [--run R] [--campaign-csv CSV] "
             "[--names FILE] [--no-check] UNION")
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in opts or a in ("--ablate-csv", "--suite-csv"):
            if i + 1 >= len(argv):
                die(a + " takes a value; " + usage)
            v = argv[i + 1]
            if a == "--ablate-csv":
                ablate_csvs.append(v)
            elif a == "--suite-csv":
                suite_csvs.append(v)
            else:
                opts[a] = v
            i += 2
        elif a == "--no-check":
            check = False
            i += 1
        elif a.startswith("-") or union is not None:
            die(usage)
        else:
            union = a
            i += 1
    if union is None:
        die(usage)
    if opts["--this"] is not None and not opts["--this"].lstrip("#").isdigit():
        die("--this takes an issue number, not " + opts["--this"])
    if opts["--run"] is not None and not opts["--run"].isdigit():
        die("--run takes a run's number, not " + opts["--run"])
    if opts["--tree"] is not None:
        REPO = os.path.abspath(opts["--tree"])
    if not ablate_csvs:
        ablate_csvs = [os.path.expanduser("~/uros-tests/ablations/ablate.csv")]
    if not suite_csvs:
        s = os.path.expanduser("~/uros-tests/suite-i386.csv")
        suite_csvs = [s] if os.path.exists(s) else []
    names_file = opts["--names"] or os.path.expanduser("~/uros-tests/host-names")
    host_names = {}
    if opts["--names"] is not None or os.path.exists(names_file):
        try:
            with open(names_file, encoding="utf-8") as f:
                for line in f:
                    w = line.split("#", 1)[0].split()
                    if len(w) >= 2:
                        host_names[w[0]] = w[1]
        except OSError as e:
            die("cannot read %s: %s" % (names_file, e))

    def machines(hosts):
        return and_list(sorted({host_names.get(h, h) for h in hosts}))

    full = git("rev-parse", "-q", "--verify", union + "^{commit}")
    if full is None:
        die("no commit %s in %s" % (union, REPO))
    epic = git("rev-parse", "-q", "--verify", opts["--epic"] + "^{commit}")
    if epic is None:
        die("no commit %s in %s, where the union's first parents end" % (opts["--epic"], REPO))
    short = full[:8]
    tree = git("rev-parse", "--short=8", full + "^{tree}")

    def of_union(abbrev):
        return len(abbrev) >= 7 and full.startswith(abbrev)

    # The union's merges, down its first parents to the first commit the epic
    # holds: a union is a row of --no-ff merges over the base it was tried on.
    merges, c = [], full
    while git("merge-base", "--is-ancestor", c, epic) is None:
        parents = (git("rev-list", "--parents", "-n", "1", c) or "").split()[1:]
        if len(parents) < 2 or len(merges) >= 64:
            die("%s is no row of merges over %s: %s is not a merge, and the epic does not hold it"
                % (short, opts["--epic"], c[:8]))
        merges.append((c, git("log", "-1", "--format=%s", c)))
        c = parents[0]
    if not merges:
        die("%s is held by %s already: no union over it" % (short, opts["--epic"]))
    base = c[:8]
    merges.reverse()
    wrong_here = []     # what does not add up, said under the sentences
    issues = []
    for m, subject in merges:
        n = re.search(r"\bfeature/(\d+)-", subject)
        if n:
            issues.append(n.group(1))
        else:
            wrong_here.append("the merge %s names no feature/N- branch: %s" % (m[:8], subject))

    branch = opts["--branch"]
    if branch is None:
        refs = (git("for-each-ref", "--points-at", full, "--format=%(refname)", "refs/heads", "refs/remotes")
                or "").splitlines()
        named = [r for r in refs if re.search(r"union", r.replace("unione", "union"))]
        local = [r[len("refs/heads/"):] for r in named if r.startswith("refs/heads/")]
        remote = [r.split("/", 3)[3] for r in named if r.startswith("refs/remotes/") and r.count("/") >= 3]
        branch = (local or remote or [None])[0]
    this = opts["--this"].lstrip("#") if opts["--this"] else None
    others = [n for n in issues if n != this]
    if this is not None and this not in issues:
        die("--this %s: #%s has no merge in the union (%s)" % (this, this, and_list("#" + n for n in issues)))
    if this is not None:
        whose = (", with " + and_list("#" + n for n in others)) if others else ""
    else:
        whose = ", of " + and_list("#" + n for n in issues)

    # The ablations, one entry per set of patches booted together: the patches
    # column names them all, the bases first, as ablate.sh applied them.
    booted = {}
    unread = 0
    for path in ablate_csvs:
        for col in rows_of(path, 14):
            # date, time, host, base, patches, arm, boot, accel, run...,
            # clock_mhz, power, harness_status, verdict, log
            if not of_union(col[3]):
                continue
            if col[5] not in ("ablated", "fixed"):
                unread += 1
                continue
            b = booted.setdefault(col[4], {"ablated": {}, "fixed": {}, "accels": {}, "hosts": set(),
                                           "runs": set(), "first": col[0] + " " + col[1],
                                           "run": ",".join(col[8:-5]).strip('"')})
            verdict = col[-2]
            b[col[5]][verdict] = b[col[5]].get(verdict, 0) + 1
            b["accels"][col[7]] = b["accels"].get(col[7], 0) + 1
            b["hosts"].add(col[2])
            b["runs"].add(os.path.dirname(col[-1]))
            b["first"] = min(b["first"], col[0] + " " + col[1])
    if unread:
        wrong_here.append("%d rows of the union in the ablate.csv files have an arm that is neither "
                          "ablated nor fixed" % unread)

    def said(patches):
        names = patches.split("+")
        bases = set()
        for n in names:
            bases |= {o[:-len(".patch")] if o.endswith(".patch") else o
                      for o in patch_header(full, n).get("Over", [])}
        given = [n for n in names if n not in bases] or names
        under = [n for n in names if n in bases and n not in given]
        s = and_list(given)
        if len(given) > 1:
            s += ", booted together"
        return s + (", over " + and_list(under) if under else "")

    def how(b):
        """Under which accelerators, as far as the rows can say it.  A Run:
        line is run-x86_64.sh's arguments, and ablate.sh adds --kvm for KVM:
        the row's accelerator is the boot's.  A Script: is given --kvm for
        KVM and nothing for TCG, and one that takes no --kvm stops ablate.sh
        at its first KVM boot, before any row: a script with rows under KVM
        took it.  One with rows under TCG alone was given nothing, and chose
        for itself -- 765-char-test-uncounted's merge test says -a kvm -- so
        it is said by its line, the accelerator its own."""
        if b["run"].startswith("-") or "kvm" in b["accels"]:
            return "under " + accels_said(b["accels"])
        return "through " + b["run"]

    groups = {}
    for patches, b in sorted(booted.items(), key=lambda kv: (kv[1]["first"], kv[0])):
        caught = b["ablated"].get("CAUGHT", 0)
        # #986: a MISSED TRY is a boot of an ask of a patch with Tries:,
        # which went on to another try: not an ask of its own.
        tried = b["ablated"].get("MISSED TRY", 0)
        at = sum(b["ablated"].values()) - tried
        passed, ft = b["fixed"].get("PASSED", 0), sum(b["fixed"].values())
        key = (caught, at, tried, passed, ft, how(b), machines(b["hosts"]))
        groups.setdefault(key, []).append(said(patches))
    parts = []
    for (caught, at, tried, passed, ft, acc, where), names in groups.items():
        each = " were each" if len(names) > 1 else " was"
        if at:
            s = "%s%s caught %d of %d %s on %s" % (and_list(names), each, caught, at, acc, where)
            if tried:
                s += ", %d tr%s missed on the way" % (tried, "y" if tried == 1 else "ies")
            s += ", the fixed tree passing %d of %d" % (passed, ft) if ft else ", the fixed tree not booted"
        else:
            s = "%s, the fixed tree alone booted, passing %d of %d %s on %s" % (
                and_list(names), passed, ft, acc, where)
        parts.append(s)
    if not booted:
        wrong_here.append("no row of the ablate.csv files given has %s for its base" % short)

    # The i386 suite: a row per run, eight runs to a suite.
    suite = {}
    for path in suite_csvs:
        for col in rows_of(path, 17):
            # date, time, host, tree, run, verdict, seconds, ..., log
            if of_union(col[3]):
                s = suite.setdefault(col[2], {"runs": 0, "passed": 0, "dirs": set()})
                s["runs"] += 1
                s["passed"] += col[5] == "PASSED"
                s["dirs"].add(os.path.dirname(col[-1]))
    if suite:
        parts.append("the i386 suite " + and_list(
            "%d of %d on %s" % (s["passed"], s["runs"], host_names.get(h, h)) for h, s in sorted(suite.items())))

    # Which ablations apply, asked of the union's own tree.
    applying = None
    if check:
        here = git("rev-parse", "-q", "--verify", "HEAD^{tree}")
        if here != git("rev-parse", full + "^{tree}"):
            die("the tree at %s is not the union's %s: give --tree with a tree at the union, or --no-check"
                % (REPO, tree))
        if git("status", "--porcelain", "--", "ablations", "scripts/ablate.sh"):
            die("%s has changes in ablations/ or scripts/ablate.sh: they are not the union's" % REPO)
        r = subprocess.run([os.path.join(REPO, "scripts", "ablate.sh"), "--check-all", "--base", full],
                           cwd=REPO, capture_output=True, text=True)
        out = r.stdout + r.stderr
        m = re.search(r"^ablate: all (\d+) patches of ablations/ still apply", out, re.M)
        rot = re.search(r"^ablate: (\d+) of the (\d+) patches of ablations/ no longer apply to \S+ -- "
                        r"regenerate them: (.*)$", out, re.M)
        if m:
            applying = "all %s ablations applying" % m.group(1)
        elif rot:
            k, total = int(rot.group(1)), int(rot.group(2))
            applying = "%d of the %d ablations applying" % (total - k, total)
            wrong_here.append("%d ablations no longer apply to the union: %s" % (k, rot.group(3)))
        else:
            die("ablate.sh --check-all said neither how many apply nor which do not (status %d):\n%s"
                % (r.returncode, out[-2000:]))
        parts.append(applying)

    sentences = ["In the union%s at %s, tree %s, over %s%s: %s." % (
        " " + branch if branch else "", short, tree, base, whose,
        "; ".join(parts) if parts else "nothing booted")]

    # The merge test, from the run's rows of ci-campaign.csv.
    wrong_boots, mt = [], None
    if opts["--run"] is not None:
        run = opts["--run"]
        rows = [c for c in rows_of(opts["--campaign-csv"], 14) if c[2] == run]
        # date, time, run_id, job, round, tree, cpu_model, mhz, accel, entry,
        # smp, opt, verdict..., log
        if not rows:
            wrong_here.append("run %s has no rows in %s: scripts/ci/pull-results.sh imports it"
                              % (run, opts["--campaign-csv"]))
        else:
            trees = sorted({c[5] for c in rows})
            if not all(of_union(t) for t in trees):
                wrong_here.append("run %s booted %s, not the union %s" % (run, and_list(trees), short))
            ok, wrong, stopped, other = [], [], [], []
            for c in rows:
                v = verdict_of(c)
                (ok if v.startswith("as it should be") else wrong if v.startswith("WRONG")
                 else stopped if v.startswith("stopped") else other).append(c)
            smp = sorted({int(c[10]) for c in rows if c[10].isdigit()}, reverse=True)
            jobs = len({c[3] for c in rows})
            counts = ["%d as they should be" % len(ok), "%d wrong" % len(wrong)]
            if stopped:
                counts.append("%d stopped" % len(stopped))
            if other:
                counts.append("%d said otherwise" % len(other))
            s = "Merge test at %s on GitHub's runners, run %s, %d job%s at -smp %s under %s, %d boots, %s" % (
                trees[0] if len(trees) == 1 else short, run, jobs, "" if jobs == 1 else "s",
                and_list(str(n) for n in smp), accels_said({c[8] for c in rows}), len(rows), and_list(counts))
            s += ":" if wrong or stopped or other else "."
            sentences.append(s)
            wrong_boots = wrong + stopped + other
            mt = (rows, ok)

    print("  ".join(sentences))
    print()
    print("%s: the rows behind it" % NAME)
    print("  union %s, tree %s, over %s (%s), merges: %s" % (
        short, tree, base, opts["--epic"], ", ".join("%s #%s" % (m[:8], n) for (m, _), n in zip(merges, issues))))
    print("  ablate.csv: %s" % ", ".join(ablate_csvs))
    for patches, b in sorted(booted.items(), key=lambda kv: (kv[1]["first"], kv[0])):
        arms = []
        for arm in ("ablated", "fixed"):
            v = b[arm]
            arms.append("%s %s" % (arm, ", ".join("%s %d" % kv for kv in sorted(v.items())) or "none"))
        print("    %s: %s; ablate.sh given %s; on %s; %s; %d run%s: %s" % (
            said(patches), "; ".join(arms),
            ", ".join("%s %d" % kv for kv in sorted(b["accels"].items(), key=lambda kv: ACCEL_ORDER.get(kv[0], 9))),
            machines(b["hosts"]), b["run"],
            len(b["runs"]), "" if len(b["runs"]) == 1 else "s", " ".join(sorted(b["runs"]))))
    if suite_csvs:
        print("  suite-i386.csv: %s" % ", ".join(suite_csvs))
        for h, s in sorted(suite.items()):
            print("    %s: %d of %d runs passed, in %s" % (host_names.get(h, h), s["passed"], s["runs"],
                                                         " ".join(sorted(s["dirs"]))))
        if not suite:
            print("    no run of the union's tree")
    if mt is not None:
        rows, ok = mt
        asked_not = sum("NOT ASKED" in verdict_of(c) for c in ok)
        unseen = sum("not seen whole" in verdict_of(c).lower() for c in ok)
        print("  run %s: %d rows in %s, jobs %s, rounds %s; as they should be %d, %d of them with NOT ASKED "
              "and %d not seen whole" % (opts["--run"], len(rows), opts["--campaign-csv"],
                                         len({c[3] for c in rows}), and_list(sorted({c[4] for c in rows})),
                                         len(ok), asked_not, unseen))
        for c in wrong_boots:
            print("    %s -- entry %s%s %s -smp %s, job %s round %s, %s %s: %s" % (
                verdict_of(c), c[9], " " + c[11] if c[11] else "", c[8], c[10], c[3], c[4], c[0], c[1], c[-1]))
    for w in wrong_here:
        print("  DOES NOT ADD UP: " + w)
    return 1 if wrong_here else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
