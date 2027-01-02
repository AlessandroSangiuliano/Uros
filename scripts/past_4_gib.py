#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# past_4_gib.py -- a file system with no room in its first 4 GiB (#725), so that the first
# file that a boot writes in it is past them:
#
#   scripts/past_4_gib.py fill IMAGE         before the boot
#   scripts/past_4_gib.py check IMAGE PATH   and after it: PATH, a file that the boot wrote,
#                                            is past them, and nothing was done before
#
# Nothing is written there to fill it: each group of blocks says in its descriptor how many of
# its own are free, and those of the first 4 GiB are made to say none.  ext_server believes
# them, as Linux does.  The numbers are kept beside the image, and put back by the check, so
# that e2fsck finds afterwards what it would have found (xfile-verify.py asks it).

import json
import re
import struct
import subprocess
import sys

sys.dont_write_bytecode = True		# nothing left in scripts/
import disk_image			# noqa: E402

LIMIT = 1 << 32


class Groups:
    """The groups of the ext2 on an image whose last block is before LIMIT, by the
    descriptors that follow its superblock."""

    def __init__(self, image):
        part = disk_image.file_system(image)
        if part is None:
            sys.exit("past-4-gib: %s has no file system" % image)
        self.image, self.start = image, part[0]
        with open(image, "rb") as f:
            f.seek(self.start * disk_image.SECTOR + 1024)
            sb = f.read(1024)
        self.first, log, = struct.unpack_from("<II", sb, 20)
        self.per_group, = struct.unpack_from("<I", sb, 32)
        self.block = 1024 << log
        self.n = (LIMIT // self.block - self.first) // self.per_group
        self.table = self.start * disk_image.SECTOR + (self.first + 1) * self.block

    def free(self, put=None):
        """How many blocks each says are free; `put' in their place, where it is given."""
        out = []
        with open(self.image, "r+b" if put is not None else "rb") as f:
            for g in range(self.n):
                f.seek(self.table + 32 * g + 12)
                out.append(struct.unpack("<H", f.read(2))[0])
                if put is not None:
                    f.seek(self.table + 32 * g + 12)
                    f.write(struct.pack("<H", put[g]))
        return out


def fill(image):
    g = Groups(image)
    was = g.free([0] * g.n)
    with open(image + ".free", "w") as f:
        json.dump(was, f)
    print("past-4-gib: the first %d groups of %s, of %d blocks each, say that they have none free of %d"
          % (g.n, image, g.per_group, sum(was)))


def check(image, path):
    g = Groups(image)
    with open(image + ".free") as f:
        was = json.load(f)
    used = [i for i, n in enumerate(g.free(was)) if n != 0]
    asked, right = 2, 0
    if not used:
        right += 1
        print("past-4-gib: [1] the boot found no room in the first %d groups, and made none" % g.n)
    else:
        print("past-4-gib: [1] WRONG -- groups %s of the first %d, which had no block free, have some"
              % (used[:8], g.n))
    r = subprocess.run(["debugfs", "-R", "blocks " + path, disk_image.in_place(image, g.start)],
                       capture_output=True, text=True)
    blocks = [int(b) for b in re.findall(r"\b\d+\b", r.stdout) if b != "0"]
    if blocks and min(blocks) * g.block >= LIMIT:
        right += 1
        print("past-4-gib: [2] the %d blocks of %s are past the first 4 GiB, from block %d on"
              % (len(blocks), path, min(blocks)))
    else:
        print("past-4-gib: [2] WRONG -- %s has %d blocks, the first of them %s, and block %d is where 4 GiB end"
              % (path, len(blocks), min(blocks) if blocks else "none", LIMIT // g.block))
    print("past-4-gib: %d of %d checks passed%s" % (right, asked, "" if right == asked else " -- WRONG"))
    return right != asked


if len(sys.argv) == 3 and sys.argv[1] == "fill":
    sys.exit(fill(sys.argv[2]))
if len(sys.argv) == 4 and sys.argv[1] == "check":
    sys.exit(check(*sys.argv[2:]))
sys.exit("usage: past_4_gib.py fill IMAGE | check IMAGE PATH")
