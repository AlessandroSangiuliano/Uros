#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# bundle-pairs.py -- every test a bundle starts has a must_report pair (#1117).
#
# scripts/run-x86_64.sh fails a boot whose test started and never finished
# only through its must_report pairs: a test with no pair that stops dead is
# passed by omission, which is what act_test (#425), cap_test (#495) and
# irq_claim_test (#590) each did once.  The harness says the rule -- "adding to
# the bundle and adding to these lists are one change" -- and nothing asked it:
# on 07/12 fperr_test's two instances were in the default bundle with no pair.
#
# This reads every bundle servers/bootstrap/CMakeLists.txt can write -- each
# file(GENERATE ... CONTENT "..."), with each of its variables standing for
# every value the file sets it to, so that a bundle only some options make is
# read as well -- and every must_report of run-x86_64.sh, and asks of each
# program a bundle starts that it be a server named below, which never ends by
# design, or a test only a session tool boots and judges, or that a pair name
# it: its start line begins "NAME:" or
# "=== NAME", or its fourth argument, the name the verdict says it by, is NAME
# or begins with "NAME ".  A pair whose lines say the test by another name
# (dma_reclaim_test prints "dma_reclaim:") names its program in that fourth
# argument.  Nothing is built or booted.
#
# Usage: scripts/bundle-pairs.py [--cmake FILE] [--harness FILE] [--conf FILE...]
#   --cmake FILE   the bundles' CMakeLists.txt (default uros/src/servers/bootstrap/CMakeLists.txt)
#   --harness FILE the harness whose pairs are read (default scripts/run-x86_64.sh)
#   --conf FILE    read these bundle files, bootstrap.conf's form, instead
# Exit status: 0 every program a server or paired · 1 a program neither,
# named, WRONG · 2 nothing to read: no bundle, no pair, or a line it cannot read.
import argparse
import os
import re
import shlex
import sys

# The programs of the bundles that are not tests: each serves, or keeps
# something, for the whole boot and never ends by design, so no line of its
# own could close a pair.  Every other program a bundle starts is a test, and
# has a pair.
SERVERS = {
    "cap_server": "serves the capabilities every task asks for",
    "exec_server": "loads the programs exec() names",
    "hal_server": "owns the devices and starts their drivers",
    "block_device_server": "serves the disks",
    "ext_server": "serves an ext2 volume",
    "proc_server": "keeps the processes, their sessions and their signals",
    "pipe_server": "serves the pipes",
    "gpu_server": "serves the display's surfaces",
    "char_server": "serves the terminals",
    "bootlog": "keeps the kernel's log in a file while the boot lasts (#915)",
}

# Tests whose bundles only a session tool boots, which judges them itself and
# says WRONG when they never report: run-x86_64.sh's verdict never reads them.
JUDGED_BY = {
    "ush": "scripts/ush-x86_64.py",
    "input_test": "scripts/ps2-input-x86_64.py",
}


def pairs_of(harness):
    """The must_report calls of the harness, as (start, end, why, name): must_report START END WHY NAME, and
    must_report_keyed MODE START END KEY WHY NAME, a pair asked of each instance apart (#1117)."""
    text = open(harness, encoding="utf-8").read().replace("\\\n", " ")
    calls = []
    for line in text.split("\n"):
        if not line.startswith(("must_report ", "must_report_keyed ")):
            continue
        try:
            words = shlex.split(line, comments=False, posix=True)
        except ValueError as e:
            raise SystemExit(f"bundle-pairs: {harness}: a must_report line it cannot read ({e}): {line[:120]}")
        if words[0] == "must_report_keyed":
            args = words[2:4] + words[5:] + [""] * 4
        else:
            args = words[1:] + [""] * 4
        calls.append(tuple(args[:4]))
    return calls


def bundles_of_cmake(path):
    """Each bundle the file can write, as (where, text): its variables stand for all their values."""
    text = open(path, encoding="utf-8").read()
    values = {}
    for name, val in re.findall(r'set\(\s*(\w+)\s+"((?:[^"\\]|\\.)*)"', text):
        values.setdefault(name, []).append(val)

    def fill(s, depth=0):
        if depth > 5:
            return s
        return re.sub(r"\$\{(\w+)\}",
                      lambda m: "".join(fill(v, depth + 1) for v in values.get(m.group(1), [""])), s)

    out = []
    for m in re.finditer(r'file\(\s*GENERATE\s+OUTPUT\s+(\S+)\s+CONTENT\s+"((?:[^"\\]|\\.)*)"', text):
        line = text.count("\n", 0, m.start()) + 1
        out.append((f"{os.path.basename(path)}:{line} ({m.group(1)})", fill(m.group(2)).replace("\\n", "\n")))
    return out


def programs_of(where, text):
    """The programs a bundle starts: of each line the second word that is not a flag, for the first is
    the name that its manifest goes by, another one for ext_server where the log is on a disk (#915)."""
    progs = []
    for n, line in enumerate(text.split("\n"), 1):
        words = line.split()
        while words and words[0].startswith("-"):
            words.pop(0)
        if not words:
            continue
        if len(words) < 2:
            raise SystemExit(f"bundle-pairs: {where}, line {n}: a name with no program: {line.strip()}")
        progs.append(os.path.basename(words[1]))
    return progs


def paired(prog, calls):
    for start, _end, _why, name in calls:
        if (start.startswith(prog + ":") or start.startswith("=== " + prog)
                or name == prog or name.startswith(prog + " ")):
            return True
    return False


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmake", default=os.path.join(root, "uros", "src", "servers", "bootstrap", "CMakeLists.txt"))
    ap.add_argument("--harness", default=os.path.join(root, "scripts", "run-x86_64.sh"))
    ap.add_argument("--conf", nargs="+")
    a = ap.parse_args()

    if a.conf:
        bundles = [(c, open(c, encoding="utf-8").read()) for c in a.conf]
    else:
        bundles = bundles_of_cmake(a.cmake)
    if not bundles:
        print(f"bundle-pairs: no bundle to read in {a.cmake}")
        return 2
    calls = pairs_of(a.harness)
    if not calls:
        print(f"bundle-pairs: no must_report in {a.harness}")
        return 2

    bad, seen = {}, set()
    for where, text in bundles:
        for prog in programs_of(where, text):
            seen.add(prog)
            if prog not in SERVERS and prog not in JUDGED_BY and not paired(prog, calls):
                bad.setdefault(prog, set()).add(where)
    for prog in sorted(bad):
        print(f"bundle-pairs: {prog}, started by {'; '.join(sorted(bad[prog]))}, is no server and no "
              f"must_report pair names it -- WRONG: a {prog} that stops dead passes by omission")
    if bad:
        return 1
    print(f"bundle-pairs: every program of {len(bundles)} bundle(s), {len(seen)} in all, is a server, is judged "
          f"by its session tool or has a must_report pair ({len(calls)} pairs read)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
