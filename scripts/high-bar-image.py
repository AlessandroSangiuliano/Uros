#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# high-bar-image.py FILE -- the memory of the card that run-x86_64.sh --high-bar puts
# above 4 GiB (#1125).
#
# 2 GiB, a hole but for a mark at the start of its first page and of its last: "UROS",
# 1125, and where in the memory the page is, 64 bits.  hal_bar_test [11] and [12] read the
# marks through the kernel's mapping.  They read back what they had written themselves,
# which any memory gives back: a base cut to 32 bits, mapped, passed.

import struct
import sys

SIZE = 2 << 30			# the harness's size=2G
PAGE = 4096


def main(argv):
    if len(argv) != 2:
        print("usage: high-bar-image.py FILE", file=sys.stderr)
        return 2
    with open(argv[1], "wb") as f:
        for at in (0, SIZE - PAGE):
            f.seek(at)
            f.write(struct.pack("<4sIQ", b"UROS", 1125, at))
        f.truncate(SIZE)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
