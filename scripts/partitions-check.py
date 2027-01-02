#!/usr/bin/env python3
#
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# Does libdriver's reader of partition tables, partitions.c, say what is on a disk? (#967)
#
# It reads what anybody may have written, in a task that programs a device's DMA.  So it is
# asked here, on the build machine, in two ways:
#   - by partitions_test, for 32 bits and for 64, built with the address and
#     undefined-behaviour sanitizers: a byte read past the end of what was given stops it, as
#     a WRONG of its own does.  It has a table for each thing that the reader compares, wrong
#     in that alone, and many that chance made out of sound ones;
#   - beside sfdisk, which is no part of what is tested.  It writes the tables, GPT and MBR,
#     and what it says is on each disk is what the reader has to say.
#
# Usage: scripts/partitions-check.py [--kvm|--tcg] [--random COUNT SEED]
#   --random   nothing but so many tables made by chance, from SEED on: for a long run
#   --kvm, --tcg  which accelerator an ablation's arm is asked under (ablate.sh): nothing is
#              booted here, and it is all one
#
# Needs gcc for both widths, with its sanitizers, and sfdisk (util-linux).  It takes some ten
# seconds, and no more than a few MiB: the disks are sparse files.
#
# Exit status: 0 when every answer is right, 1 when one is WRONG, 2 when it could not ask.

import concurrent.futures as cf
import json
import os
import random
import re
import subprocess
import sys
import tempfile

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "uros", "src")
UROS = "7f12d6f7-a523-48bb-b52c-4902db1c0058"
LINUX = "0fc63daf-8483-4772-8e79-3d69d8477de4"
ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
MIB = 1 << 20

asked = wrong = 0
os.environ["LC_ALL"] = "C.UTF-8"


def say(what, right, why=""):
    global asked, wrong
    asked += 1
    wrong += not right
    print("partitions-check: %s: %s" % (what, "OK" if right else "WRONG -- " + why))


class Cannot(Exception):
    pass


def cannot(why):
    raise Cannot(why)


def build(d, bits):
    out = os.path.join(d, "partitions_test_%d" % bits)
    r = subprocess.run(["gcc", "-m%d" % bits, "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                        "-D_FILE_OFFSET_BITS=64", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I" + os.path.join(SRC, "lib", "libdriver"),
                        os.path.join(SRC, "tests", "partitions_test", "partitions_test.c"),
                        os.path.join(SRC, "lib", "libdriver", "partitions.c"), "-o", out],
                       capture_output=True, text=True)
    return out, r.returncode, r.stderr


def run_test(tool, args):
    r = subprocess.run([tool, *args], capture_output=True, text=True, errors="replace")
    bad = [l for l in r.stdout.splitlines() if ": WRONG" in l]
    bad += [l.strip() for l in r.stderr.splitlines() if "runtime error" in l or "ERROR: AddressSanitizer" in l]
    end = r.stdout.splitlines()[-1] if r.stdout else "it said nothing"
    return r.returncode == 0 and not bad, end, bad


# What the reader says of a disk: the table, the partitions that it would serve, and those that it refuses.
def ours(tool, image, block):
    r = subprocess.run([tool, "--read", image, str(block)], capture_output=True, text=True)
    lines = r.stdout.splitlines()
    if r.returncode != 0 or not lines:
        return "nothing: " + r.stderr.strip()[-200:], [], []
    good, refused = [], []
    for l in lines[1:]:
        m = re.match(r'(\d+) (\d+) (\d+) (\S+) (\S+) (ours|another\'s) "(.*)"( refused: .*)?$', l)
        if m:
            n, first, last, kind, ident, whose, name, no = m.groups()
            (refused if no else good).append((int(n), int(first), int(last), kind, ident, name, whose == "ours"))
    return lines[0], good, refused


# And what sfdisk says of it.
def theirs(image, block):
    r = subprocess.run(["sfdisk", "--json", "--sector-size", str(block), image], capture_output=True, text=True)
    if r.returncode != 0:
        return "no table", []
    t = json.loads(r.stdout)["partitiontable"]
    out = []
    for p in t.get("partitions", []):
        n = int(re.search(r"(\d+)$", p["node"]).group(1))
        first, last = p["start"], p["start"] + p["size"] - 1
        if t["label"] == "gpt":
            kind = p["type"].lower()
            out.append((n, first, last, kind, p["uuid"].lower(), p.get("name", ""), kind == UROS))
        else:
            out.append((n, first, last, "0x%02x" % int(p["type"], 16), "%s-%02x" % (t["id"][2:], n), "", False))
    return "a GPT" if t["label"] == "gpt" else "an MBR", sorted(out)


def make(image, size, block, script):
    with open(image, "wb") as f:
        f.truncate(size)
    r = subprocess.run(["sfdisk", "--quiet", "--no-reread", "--sector-size", str(block), image],
                       input=script, capture_output=True, text=True)
    if r.returncode != 0:
        cannot("sfdisk made no table: %s" % r.stderr.strip()[-300:])


def compare(tool, image, block, what, only=None):
    a, b = ours(tool, image, block), theirs(image, block)
    want = [p for p in b[1] if only is None or p[0] in only]
    refused = [] if only is None else a[2]
    say(what, a[0] == b[0] and a[1] == want and (only is not None or not a[2]),
        "the reader says %s, %s, refused %s; sfdisk says %s, %s" % (a[0], a[1], a[2], b[0], want))
    return a[1], refused


def beside_sfdisk(tool, d):
    image = os.path.join(d, "disk")
    gpt = ("label: gpt\n"
           "size=1MiB, type=%s, name=\"EFI system partition\"\n"
           "size=20MiB, type=%s, name=\"root\"\n"
           "size=20MiB, type=%s, name=\"citt\u00e0 di \u65e5\u672c \U0001f431\"\n"
           "type=%s, name=\"uros\", attrs=\"LegacyBIOSBootable\"\n" % (ESP, LINUX, UROS, UROS))
    for block in (512, 4096):
        make(image, 64 * MIB, block, gpt)
        got, _ = compare(tool, image, block, "a GPT of four partitions, blocks of %d" % block)
        if len(got) != 4 or [p[6] for p in got] != [False, False, True, True]:
            say("two of the four are Uros's", False, str(got))
        # The first copy gone: header and entries.  The second has the same.
        with open(image, "r+b") as f:
            f.seek(block)
            f.write(bytes(block + 16384))
        again = ours(tool, image, block)
        say("the same by its second copy", again[0] == "a GPT" and again[1] == got and got, str(again))
    make(image, 64 * MIB, 512, "label: gpt\ntable-length: 256\n"
         "%s200 : start=4096, size=2048, type=%s, name=\"two hundred\"\n"
         "%s3 : start=8192, size=1, type=%s\n" % (image, UROS, image, LINUX))
    compare(tool, image, 512, "a GPT of 256 entries, two of them in use")
    make(image, 3 << 40, 512, "label: gpt\nsize=2500GiB, type=%s, name=\"large\"\ntype=%s, name=\"past 2 TiB\"\n"
         % (LINUX, UROS))
    compare(tool, image, 512, "a GPT of 3 TiB")
    make(image, 64 * MIB, 512, "label: gpt\n")
    compare(tool, image, 512, "a GPT of no partition")
    make(image, 64 * MIB, 512, "label: dos\nlabel-id: 0x1a2b3c4d\nsize=10MiB, type=83, bootable\nsize=10MiB, type=7\n"
         "size=1MiB, type=82\n")
    compare(tool, image, 512, "an MBR of three partitions")
    make(image, 64 * MIB, 512, "label: dos\nlabel-id: 0x0000beef\nsize=10MiB, type=83\ntype=5\nsize=4MiB, type=83\n"
         "type=83\n")
    _, refused = compare(tool, image, 512, "an MBR with two partitions inside another: those of the table", {1})
    say("the one that holds them is refused", [p[0] for p in refused] == [2], str(refused))
    make(image, 64 * MIB, 512, "label: dos\n")
    compare(tool, image, 512, "an MBR of no partition")
    with open(image, "wb") as f:
        f.truncate(64 * MIB)
    compare(tool, image, 512, "a disk with no table")

    # Forty more, whose partitions chance has put: their entries in any order, with room
    # between.  Many at a time, for sfdisk sleeps a quarter of a second after each.
    r = random.Random(967)
    tables = []
    for i in range(40):
        image = os.path.join(d, "disk%dx" % i)
        block = r.choice((512, 4096))
        size = r.randrange(8, 4096) * MIB
        where = sorted(r.sample(range(2048, size // block - 40), 2 * r.randrange(1, 129) if i else 256))
        entries = r.sample(range(1, 129), len(where) // 2)
        script = "label: gpt\nfirst-lba: 40\n"
        for n, first, end in zip(entries, where[::2], where[1::2]):
            script += "%s%d : start=%d, size=%d, type=%s, name=\"%s\"\n" % (
                image, n, first, end - first, r.choice((UROS, LINUX, ESP)),
                "".join(r.choice("abcxyz 0123-_.\u00e8\u20ac") for _ in range(r.randrange(37))))
        tables.append((image, size, block, script, len(entries)))

    def one(table):
        image, size, block, script, n = table
        make(image, size, block, script)
        a, b = ours(tool, image, block), theirs(image, block)
        if a[0] == b[0] == "a GPT" and a[1] == b[1] and not a[2] and len(a[1]) == n:
            return ""
        return "the reader says %s, refused %s; sfdisk says %s" % (a[1], a[2], b[1])

    with cf.ThreadPoolExecutor(8) as pool:
        why = [w for w in pool.map(one, tables) if w]
    say("%d GPTs of 40 by chance" % (40 - len(why)), not why, "".join(why[:1]))


def main():
    only = [a for a in sys.argv[1:] if a not in ("--kvm", "--tcg")]
    if only and (len(only) != 3 or only[0] != "--random"):
        cannot("usage: scripts/partitions-check.py [--kvm|--tcg] [--random COUNT SEED]")
    try:
        v = subprocess.run(["sfdisk", "--version"], capture_output=True, text=True).stdout.strip()
    except OSError:
        cannot("there is no sfdisk here")
    with tempfile.TemporaryDirectory() as d, cf.ThreadPoolExecutor(3) as pool:
        tools = {}
        for bits, (tool, rc, err) in zip((32, 64), pool.map(lambda b: build(d, b), (32, 64))):
            if rc != 0:
                cannot("partitions_test does not build for %d bits: %s" % (bits, err.strip()[:600]))
            tools[bits] = tool
        tests = [pool.submit(run_test, tools[b], only) for b in (32, 64)]
        if not only:
            print("partitions-check: beside %s" % v)
            beside_sfdisk(tools[64], d)
        for bits, t in zip((32, 64), tests):
            right, end, bad = t.result()
            say("%d bits, %s" % (bits, end.replace("partitions_test: ", "")), right, " | ".join(bad)[:900])
    print("partitions-check: %d answers, %d WRONG" % (asked, wrong))


try:
    main()
except Cannot as why:
    print("partitions-check: NOT ASKED, %s" % why)
    sys.exit(2)
sys.exit(wrong != 0)
