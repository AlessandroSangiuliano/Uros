#!/usr/bin/env python3
# Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# disk_image.py -- where the file system is on a disk's image, for the checks of what a
# boot wrote (xfile-verify.py, ext2-times-check.py), and a partition made a disk of its own,
# or a file system made a partition (run-x86_64.sh --queue-root, #965, #967):
#
#   scripts/disk_image.py first-partition IMAGE OUT
#   scripts/disk_image.py in-a-gpt FILESYSTEM OUT uros|linux NAME [SECTORS]
#
# The first writes what the first partition of IMAGE holds to OUT, which is then a whole disk
# with a file system and no table.  The second makes OUT a disk with a GPT that sfdisk writes,
# whose one partition, of Uros's type or of Linux's, is what FILESYSTEM holds, or no more of it
# than SECTORS.
#
#   scripts/disk_image.py ext2-partitions IMAGE...
#
# prints how many partitions of those disks, between them, hold an ext2 file system: what who
# reads them back in the machine must find on them (disks-attached.sh, #1125).
#
#   scripts/disk_image.py names-twice IMAGE...
#
# prints each name that two partitions of those disks have, by their GPTs (run-x86_64.sh).

import os
import struct
import subprocess
import sys

SECTOR = 512
EXT2_SUPER_MAGIC = 0xEF53
TYPES = {"uros": "7f12d6f7-a523-48bb-b52c-4902db1c0058",
         "linux": "0fc63daf-8483-4772-8e79-3d69d8477de4"}


def partitions(image, names=None):
    """Where each partition of a disk begins and how long it is, in sectors, by its GPT or by
    the four entries of its MBR, in their order; none where it has no table.  And what a GPT
    calls each, put in `names'."""
    with open(image, "rb") as f:
        mbr = f.read(SECTOR)
        if len(mbr) != SECTOR or mbr[510:512] != b"\x55\xaa":
            return []
        if mbr[446 + 4] != 0xee:
            four = [struct.unpack_from("<II", mbr, 446 + 16 * i + 8) for i in range(4)]
            return [(start, count) for start, count in four if count != 0]
        # Its header is in the disk's second block, and its numbers are of blocks.
        for block in (SECTOR, 4096):
            f.seek(block)
            header = f.read(SECTOR)
            if header[:8] == b"EFI PART":
                break
        else:
            return []
        entries, number, size = struct.unpack_from("<QII", header, 72)
        f.seek(entries * block)
        table = f.read(number * size)
    found = []
    for at in range(0, len(table) - 127, size):
        first, last = struct.unpack_from("<QQ", table, at + 32)
        if table[at:at + 16] != bytes(16):
            found.append((first * block // SECTOR, (last - first + 1) * block // SECTOR))
            if names is not None:
                names.append(table[at + 56:at + 128].decode("utf-16-le", "replace").rstrip("\0"))
    return found


def ext2_partitions(image):
    """How many of a disk's partitions begin an ext2."""
    found = 0
    with open(image, "rb") as f:
        for start, _ in partitions(image):
            f.seek(start * SECTOR + 1024 + 56)
            found += f.read(2) == struct.pack("<H", EXT2_SUPER_MAGIC)
    return found


def first_partition(image):
    """Where the first partition of a disk begins and how long it is, in sectors; None where
    it has none."""
    return next(iter(partitions(image)), None)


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


def in_place(image, start):
    """The file system that begins at sector `start' of IMAGE, as e2fsprogs' programs take
    its name: a copy of one of 5 GiB is not made to read a file of it (#725)."""
    return f"{image}?offset={start * SECTOR}" if start else image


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


def in_a_gpt(fs, out, kind, name, sectors=None):
    size = os.path.getsize(fs)
    if sectors is not None:
        size = min(size, int(sectors) * SECTOR)
    with open(out, "wb") as f:
        f.truncate(2048 * SECTOR + size + 1024 * 1024)
    r = subprocess.run(["sfdisk", "--quiet", "--no-reread", out], capture_output=True, text=True,
                       input=f'label: gpt\nstart=2048, size={size // SECTOR}, type={TYPES[kind]}, name="{name}"\n')
    if r.returncode != 0:
        print(f"disk_image.py: sfdisk made no table on {out}: {r.stderr.strip()[-300:]}", file=sys.stderr)
        return 1
    # What is not zero, so that a large one takes no more room than it did.
    with open(fs, "rb") as src, open(out, "r+b") as dst:
        for at in range(0, size, 1 << 20):
            chunk = src.read(min(1 << 20, size - at))
            if chunk.strip(b"\0"):
                dst.seek(2048 * SECTOR + at)
                dst.write(chunk)
    return 0


def main(argv):
    if len(argv) > 1 and argv[1] == "ext2-partitions":
        print(sum(ext2_partitions(image) for image in argv[2:]))
        return 0
    if len(argv) > 1 and argv[1] == "names-twice":
        names = []
        for image in argv[2:]:
            partitions(image, names)
        print(", ".join(sorted({n for n in names if n and names.count(n) > 1})))
        return 0
    if len(argv) in (6, 7) and argv[1] == "in-a-gpt" and argv[4] in TYPES:
        return in_a_gpt(*argv[2:])
    if len(argv) != 4 or argv[1] != "first-partition":
        print("usage: disk_image.py first-partition IMAGE OUT\n"
              "       disk_image.py in-a-gpt FILESYSTEM OUT uros|linux NAME [SECTORS]\n"
              "       disk_image.py ext2-partitions IMAGE...\n"
              "       disk_image.py names-twice IMAGE...", file=sys.stderr)
        return 2
    part = first_partition(argv[2])
    if part is None or not copy_out(argv[2], *part, argv[3]):
        print(f"disk_image.py: {argv[2]} has no whole first partition", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
