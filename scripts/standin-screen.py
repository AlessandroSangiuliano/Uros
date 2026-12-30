#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
"""A machine with a screen and a serial line, and no guest (#1120).

fbcons-readback.py says what a screen shows, and a kernel cannot be asked to
show it what its rules are about: a text over two rows, rows too short to look
for in the log, a line that was on the wire before the typing it would be the
answer to.  harness-lifecycle-check.sh's screensays puts this in front of the
real qemu on PATH, under its name.  It takes the options that tool gives qemu
and looks at two: -serial pipe:NAME and -monitor unix:PATH,...

What it says and shows is in files, named by the environment:
  STANDIN_WIRE     the text put on the serial line as it starts
  STANDIN_ANSWER   the text put there when something is typed; none, no answer
  STANDIN_SCREEN   the rows of its screen, one a line, ASCII
  STANDIN_COLS     the columns of its screen (default 40)

A screendump is drawn with the kernel's own font, as fbcons-readback.py's own
parser reads it, white on black.  Every other command of the monitor's is
answered with a prompt and does nothing.
"""

import importlib.util
import os
import re
import socket
import sys
import threading

sys.dont_write_bytecode = True		# nothing is to be left in scripts/
HERE = os.path.dirname(os.path.realpath(__file__))
ROWS = 12


def text_of(name):
    path = os.environ.get(name)
    return open(path).read() if path else ""


def option(argv, name, prefix):
    value = argv[argv.index(name) + 1] if name in argv else ""
    return value[len(prefix):] if value.startswith(prefix) else None


def draw(path):
    """The screen as a P6 PPM, the way a screendump is."""
    spec = importlib.util.spec_from_file_location(
        "fbcons_readback", os.path.join(HERE, "fbcons-readback.py"))
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    font = tool.load_font(os.path.join(tool.REPO, tool.FONT_H))
    cols = int(os.environ.get("STANDIN_COLS", "40"))
    rows = text_of("STANDIN_SCREEN").splitlines()[:ROWS]
    pix = bytearray()
    for r in range(ROWS):
        line = (rows[r] if r < len(rows) else "").ljust(cols)[:cols]
        for y in range(16):
            for ch in line:
                bits = 0 if ch == " " else font[ord(ch)][y]
                for x in range(8):
                    pix += b"\xaa" * 3 if bits >> (7 - x) & 1 else b"\0" * 3
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (cols * 8, ROWS * 16) + pix)


def monitor(server):
    while True:
        s, _ = server.accept()
        with s:
            s.sendall(b"a stand-in's monitor\r\n(qemu) ")
            for line in s.makefile("rb"):
                m = re.match(rb"screendump (\S+)", line)
                if m:
                    draw(m.group(1).decode())
                try:
                    s.sendall(b"(qemu) ")
                except OSError:
                    break


def main():
    mon = option(sys.argv, "-monitor", "unix:")
    fifo = option(sys.argv, "-serial", "pipe:")
    if mon is None or fifo is None:
        print("standin-screen: no -serial pipe:NAME and -monitor unix:PATH",
              file=sys.stderr)
        return 1
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(mon.split(",")[0])
    server.listen(1)
    threading.Thread(target=monitor, args=(server,), daemon=True).start()
    wire = os.open(fifo + ".out", os.O_RDWR)
    typed = os.open(fifo + ".in", os.O_RDWR)
    os.write(wire, text_of("STANDIN_WIRE").encode())
    while os.read(typed, 4096):
        os.write(wire, text_of("STANDIN_ANSWER").encode())
    return 0


if __name__ == "__main__":
    sys.exit(main())
