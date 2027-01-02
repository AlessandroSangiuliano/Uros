#!/usr/bin/env python3
#
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# The disks of volume_test (#967): six, whose tables sfdisk writes, as the machines have them
# that Uros is installed on, with another system's partitions beside its own.
#
#   scripts/volume_disks.py make DIR     vol-a.img to vol-f.img there, and vol.sums
#   scripts/volume_disks.py check DIR    after the boot: what was not the test's to write is
#                                        byte for byte what it was, and what it wrote is there
#
# In every partition the first block and the last say which one they are of, and by which table,
# and the rest of another system's is noise.  The disks, by the ends of their serial numbers:
#
#   A   a GPT: an EFI system partition and Linux's root, which nobody may write; `uros' and
#       `next', one right after the other; two called `twice'; `both', as one of E's is
#       called; and `allowed', of Linux's type, that the test's manifest lets it write
#   B   a GPT whose first copy is gone
#   C   an MBR, Linux's and Windows's
#   D   a GPT that does not hold, in either copy
#   E   a GPT, by the other driver
#   F   no table, and two of them put by further on, for the test to write in turn
#
# Exit status: 0 made, or as it should be; 1 something is not; 2 it could not be done.

import hashlib
import json
import os
import random
import subprocess
import sys

UROS = "7f12d6f7-a523-48bb-b52c-4902db1c0058"
LINUX = "0fc63daf-8483-4772-8e79-3d69d8477de4"
ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
B = 512
WROTE = b"volume_test wrote here"
PUT_BY = 16384			# F's tables, each its first 34 blocks and its last 33
KEPT = 67


def ident(disk, n):
    return "96700000-0000-4000-8000-0000000000%s%d" % (disk, n)


# Of each: number, first block, blocks, type, name.
TABLES = {
    "a": [(1, 2048, 2048, ESP, "EFI system partition"), (2, 4096, 8192, LINUX, "root"),
          (3, 12288, 8192, UROS, "uros"), (4, 20480, 8192, UROS, "next"),
          (5, 28672, 2048, UROS, "twice"), (6, 30720, 2048, UROS, "twice"),
          (7, 32768, 2048, UROS, "both"), (8, 34816, 2048, LINUX, "allowed")],
    "b": [(1, 2048, 4096, UROS, "second")],
    "d": [(1, 2048, 4096, UROS, "lost")],
    "e": [(1, 2048, 2048, UROS, "both"), (3, 8192, 2048, UROS, "comes back")],
    "f": [(1, 2048, 2048, UROS, "stays"), (2, 4096, 2048, UROS, "goes"), (3, 6144, 1024, UROS, "moves")],
    "f2": [(1, 2048, 2048, UROS, "stays"), (3, 8192, 1024, UROS, "moves"), (4, 10240, 1024, UROS, "comes")],
}
MBR = [(1, 2048, 8192, "83"), (2, 10240, 16384, "7")]
SIZES = {"a": 40960, "b": 16384, "c": 32768, "d": 16384, "e": 16384, "f": 32768, "f2": 32768}


def sfdisk(image, script):
    r = subprocess.run(["sfdisk", "--quiet", "--no-reread", image], input=script, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("volume_disks: sfdisk made no table on %s: %s" % (image, r.stderr.strip()[-300:]))


def mark(f, disk, n, first, blocks, noise):
    if noise:
        f.seek(first * B)
        f.write(random.Random("%s%d" % (disk, n)).randbytes(blocks * B))
    for block, which in ((first, b"first"), (first + blocks - 1, b"last")):
        f.seek(block * B)
        f.write((b"%s/%d %s of %s" % (disk[0].upper().encode(), n, which, disk.encode())).ljust(32, b"."))


def gpt(d, disk):
    image = os.path.join(d, "vol-%s.img" % disk)
    with open(image, "wb") as f:
        f.truncate(SIZES[disk] * B)
    script = "label: gpt\nlabel-id: 96700000-0000-4000-8000-0000000000%s0\n" % disk[0]
    for n, first, blocks, kind, name in TABLES[disk]:
        script += "%s%d : start=%d, size=%d, type=%s, uuid=%s, name=\"%s\"\n" % (
            image, n, first, blocks, kind, ident(disk[0], n), name)
    sfdisk(image, script)
    with open(image, "r+b") as f:
        for n, first, blocks, kind, _ in TABLES[disk]:
            mark(f, disk, n, first, blocks, kind != UROS)
    return image


# What must be the same after the boot, by its blocks: another system's, and the tables.
def kept(disk):
    n = SIZES[disk]
    if disk == "a":
        return [(0, 34), (n - 33, 33)] + [(p[1], p[2]) for p in TABLES["a"] if p[0] in (1, 2)]
    return [(0, n)] if disk in "bcd" else []


def sums(d):
    out = {}
    for disk in "abcd":
        with open(os.path.join(d, "vol-%s.img" % disk), "rb") as f:
            for first, blocks in kept(disk):
                f.seek(first * B)
                out["%s %d+%d" % (disk, first, blocks)] = hashlib.sha256(f.read(blocks * B)).hexdigest()
    return out


def make(d):
    for disk in ("a", "b", "d", "e", "f", "f2"):
        gpt(d, disk)
    with open(os.path.join(d, "vol-b.img"), "r+b") as f:
        f.seek(B)
        f.write(bytes(33 * B))
    with open(os.path.join(d, "vol-d.img"), "r+b") as f:
        for block in (1, SIZES["d"] - 1):
            f.seek(block * B + 60)
            f.write(b"!")
    # F has no table yet: the two are put by, and the second disk was made for its own.
    tables = b""
    for disk in ("f", "f2"):
        with open(os.path.join(d, "vol-%s.img" % disk), "rb") as f:
            tables += f.read(34 * B)
            f.seek((SIZES[disk] - 33) * B)
            tables += f.read(33 * B)
    with open(os.path.join(d, "vol-f.img"), "r+b") as f:
        f.write(bytes(34 * B))
        f.seek((SIZES["f"] - 33) * B)
        f.write(bytes(33 * B))
        for n, first, blocks, _, _ in TABLES["f2"]:
            mark(f, "f2", n, first, blocks, False)
        f.seek(PUT_BY * B)
        f.write(tables)
    os.unlink(os.path.join(d, "vol-f2.img"))
    image = os.path.join(d, "vol-c.img")
    with open(image, "wb") as f:
        f.truncate(SIZES["c"] * B)
    sfdisk(image, "label: dos\nlabel-id: 0x1a2b3c4d\n" + "".join(
        "%s%d : start=%d, size=%d, type=%s\n" % (image, n, first, blocks, kind) for n, first, blocks, kind in MBR))
    with open(image, "r+b") as f:
        for n, first, blocks, _ in MBR:
            mark(f, "c", n, first, blocks, True)
    with open(os.path.join(d, "vol.sums"), "w") as f:
        json.dump(sums(d), f)


def check(d):
    with open(os.path.join(d, "vol.sums")) as f:
        was = json.load(f)
    now = sums(d)
    changed = [k for k in was if now.get(k) != was[k]]
    print("volume-disks: %d stretches of tables and of other systems' partitions, compared with what they were "
          "before the boot: %s" % (len(was), "WRONG -- not the same: " + ", ".join(changed) if changed else "the same"))
    # What the test wrote, where the partitions are by the table that sfdisk wrote.
    missing = []
    for n, last in ((3, True), (8, False)):
        _, first, blocks, _, name = next(p for p in TABLES["a"] if p[0] == n)
        with open(os.path.join(d, "vol-a.img"), "rb") as f:
            f.seek((first + blocks - 1 if last else first) * B)
            if f.read(len(WROTE)) != WROTE:
                missing.append(name)
    print("volume-disks: what volume_test wrote, in the last block of one partition and the first of another: %s"
          % ("WRONG -- not in " + " and ".join(missing) if missing else "there"))
    return 1 if changed or missing else 0


if len(sys.argv) != 3 or sys.argv[1] not in ("make", "check"):
    sys.exit("usage: scripts/volume_disks.py make|check DIR")
try:
    sys.exit(make(sys.argv[2]) if sys.argv[1] == "make" else check(sys.argv[2]))
except OSError as e:
    print("volume_disks: %s" % e, file=sys.stderr)
    sys.exit(2)
