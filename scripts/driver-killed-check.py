#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# driver-killed-check.py -- what driver_killed_test wrote while the driver of the disk was
# killed under it (#968), read by the host off the disk's image after the boot:
#
#   scripts/driver-killed-check.py IMAGE PATH PAGES
#
# PATH, on the file system of IMAGE's first partition, has the PAGES pages that were said to be
# on the disk, each with what was put in that one, and may have one more, which was on its way
# when the test ended; and e2fsck finds nothing to mend.

import os
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True		# nothing left in scripts/
import disk_image			# noqa: E402

PAGE = 4096
WORDS = PAGE // 8
MIX = 0x9E3779B97F4A7C15		# driver_killed_test.c's FILE_WORD()


def page_of(n):
    return struct.pack("<%dQ" % WORDS, *(((n << 32 | i) * MIX) & (1 << 64) - 1 for i in range(WORDS)))


def main(image, path, pages):
    asked, right = 2, 0
    part = disk_image.file_system(image)
    if part is None:
        sys.exit("driver-killed-check: %s has no file system -- WRONG" % image)
    fs = disk_image.in_place(image, part[0])
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(image))) as d:
        out = os.path.join(d, "file")
        subprocess.run(["debugfs", "-R", "dump %s %s" % (path, out), fs], capture_output=True)
        data = open(out, "rb").read() if os.path.exists(out) else b""
    wrong = [n for n in range(pages) if data[n * PAGE:(n + 1) * PAGE] != page_of(n)]
    if not wrong and pages != 0 and pages * PAGE <= len(data) <= (pages + 1) * PAGE:
        right += 1
        print("driver-killed-check: [1] the %d pages of %s are on the disk, each as it was written"
              % (pages, path))
    else:
        print("driver-killed-check: [1] WRONG -- %s has %d bytes, where %d pages were said to be on the "
              "disk, and %d of them are not as they were written, the first %s"
              % (path, len(data), pages, len(wrong), wrong[0] if wrong else "none"))
    r = subprocess.run(["e2fsck", "-fn", fs], capture_output=True, text=True)
    if r.returncode == 0:
        right += 1
        print("driver-killed-check: [2] e2fsck finds nothing to mend")
    else:
        print("driver-killed-check: [2] WRONG -- e2fsck, exit %d: %s"
              % (r.returncode, " | ".join(r.stdout.strip().splitlines()[-4:])[:180]))
    print("driver-killed-check: %d of %d checks passed%s"
          % (right, asked, "" if right == asked else " -- WRONG"))
    return right != asked


if len(sys.argv) != 4 or not sys.argv[3].isdigit():
    sys.exit("usage: driver-killed-check.py IMAGE PATH PAGES")
sys.exit(main(sys.argv[1], sys.argv[2], int(sys.argv[3])))
