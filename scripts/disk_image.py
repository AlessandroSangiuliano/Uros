#!/usr/bin/env python3
# Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# disk_image.py -- where the file system is on a disk's image, for the checks of what a
# boot wrote (xfile-verify.py, ext2-times-check.py), and a partition made a disk of its own:
#
#   scripts/disk_image.py first-partition IMAGE OUT
#
# writes what the first partition of IMAGE holds to OUT, which is then a whole disk with a
# file system and no table (run-x86_64.sh --queue-root, #965).

import struct
import sys

SECTOR = 512
EXT2_SUPER_MAGIC = 0xEF53


def first_partition(image):
    """Where the first partition of a disk with an MBR begins and how long it is, in
    sectors; None where there is no table, or nothing in its first entry."""
    with open(image, "rb") as f:
        mbr = f.read(SECTOR)
    if len(mbr) != SECTOR or mbr[510:512] != b"\x55\xaa":
        return None
    start, count = struct.unpack_from("<II", mbr, 446 + 8)
    return (start, count) if count else None


def file_system(image):
    """The same of the ext2 that a boot was given: the first partition's, or the whole
    disk's where it has no table."""
    part = first_partition(image)
    if part is not None:
        return part
    with open(image, "rb") as f:
        head = f.read(2048)
        size = f.seek(0, 2)
    if len(head) == 2048 and \
            struct.unpack_from("<H", head, 1024 + 56)[0] == EXT2_SUPER_MAGIC:
        return 0, size // SECTOR
    return None


def copy_out(image, start, count, out):
    with open(image, "rb") as src, open(out, "wb") as dst:
        src.seek(start * SECTOR)
        left = count * SECTOR
        while left > 0:
            chunk = src.read(min(left, 1 << 20))
            if not chunk:
                return False
            dst.write(chunk)
            left -= len(chunk)
    return True


def main(argv):
    if len(argv) != 4 or argv[1] != "first-partition":
        print("usage: disk_image.py first-partition IMAGE OUT", file=sys.stderr)
        return 2
    part = first_partition(argv[2])
    if part is None or not copy_out(argv[2], *part, argv[3]):
        print(f"disk_image.py: {argv[2]} has no whole first partition", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
