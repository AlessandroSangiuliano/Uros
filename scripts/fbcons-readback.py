#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# fbcons-readback.py — did the kernel actually DRAW what it said? (#568)
#
# x86-64 grew a second output: the linear framebuffer the loader sets up,
# drawn into by x86_64/ddb/fbcons.c.  A screenshot proves nothing by itself --
# a picture of a blank screen and a picture of a broken blitter are both
# pictures -- so this does not look at the screen, it READS it.
#
# 🔑 THE FONT IS THE KEY, AND IT IS THE KERNEL'S OWN.  Every glyph is eight
# pixels by sixteen and comes from device/fbcons_font.h, which this script
# parses rather than reimplements.  So each 8x16 cell of the screendump can be
# turned back into the exact glyph that produced it: not an OCR that might be
# wrong, an inversion of a table both sides share.  What comes back is compared
# against the serial log of the same boot.
#
# 🔑 AND SO IS WHAT EACH GLYPH IS (#661).  The console decodes the UTF-8 it is
# handed and draws the glyph the font's Unicode table names, from the same
# header; this parses that table too, reads every cell as the character its
# glyph is, and passes the serial log through the same table before comparing.
# An em dash is glyph 0xC4 on the panel, which the table says U+2500 is too:
# both sides read it as U+2500, and a line agrees when the screen shows what
# the wire said.  A character the font has no glyph for is drawn as ■ and
# stays itself on the wire's side, so that line disagrees: it does not read
# on the screen as on the wire.
#
# That makes the failures distinguishable, which is the whole point:
#
#   - a blank screen                 -> nothing was drawn
#   - cells that match no glyph      -> the blitter draws, but wrongly
#   - text that is not in the log    -> it draws something else
#   - text that IS in the log        -> the byte the kernel emitted reached
#                                       the panel, pixel for pixel
#
# 🔑 THE SCREEN COMES AFTER THE WIRE (#1147).  The console puts a byte on the
# wire and marks the cell that it changed; the marked cells are drawn after
# that, a glyph at a time and outside the port's hold, and an idle processor
# that is handed a thread leaves them for another (#849).  So a machine stopped
# as a line reaches the wire can have that line still to draw, and a glyph half
# drawn.  A look with a cell that is no glyph is not the last one, then, and
# neither is one at a stopped machine that lacks what was asked for: it runs
# on for a millisecond, twice as long each time up to --poll seconds, and is
# looked at again, LOOKS times in all.  What the last of them does not show was
# not drawn.
#
# 🔑 AND IT MOVES ON (#1112).  Under KVM a boot can say more than the screen
# holds in a few milliseconds.  So a machine to be stopped is stopped as the
# last byte of --wait-for comes: the monitor is connected before that, and the
# wire wakes the wait up.  And that a text is not on the screen says something
# where it could have been: with a line there that the wire said before it, and
# one from after it, it was not drawn; with none from before it the screen has
# moved on from it, and nothing is judged.  A row that the wire does not have
# can be one drawn half way over what stood in its place, whole glyph by whole
# glyph: a look with no such row says that the screen and the wire agree.
#
# ⚠️ -vga std, explicitly.  QEMU's -nographic hides the display without
# removing the device, so the ordinary dev loop already has a framebuffer; but
# a test whose subject is the framebuffer must say which one it asked for.
#
# Usage:
#   scripts/fbcons-readback.py [--build DIR] [--entry N] [--kvm] [--smp N]
#                              [--wait-for TEXT] [--budget S] [--out DIR]
#                              [--no-uart [--poll S]]
#                              [--cdrom ISO] [--all-lines [--poll S]]
#
# Exit:  0  the screen's text was found in the serial log; and where no row of
#           it is long enough to look for there, 0 if what --expect, --absent
#           and --once asked held (#1120)
#        1  the screen disagreed with the log -- a row the log does not have,
#           or, with --all-lines, a line of the log no look saw, or a kernel
#           whose -f is not the boot's -- or is blank, or never opened; or it
#           is not as --expect, --absent or --once asked
#        2  the experiment could not be run, or compared nothing: no qemu,
#           no monitor, no boot, a monitor or a screendump that broke, an
#           entry grub.cfg does not have, a --wait-for found before the
#           screen existed, a text asked for that the screen has moved on
#           from (#1112), a run that was stopped and continued while it
#           waited on its machine (a Ctrl-Z and fg; one during make-disk, or
#           after the last look, leaves the verdict standing), a lock that
#           was not this run's any more when it ended, a report that could
#           not be written -- stdout's reader gone, a full disk: stdout goes
#           out a line at a time, and a verdict the run cannot say is not
#           one it gives (a stdout closed when the run starts is written
#           nothing, and the run ends with its own status); --all-lines is
#           not given with --kvm either
#  128+n    stopped by TERM, HUP or INT: the run gives the lock it made, the
#           fifos, the monitor's socket and qemu back, then dies by that
#           signal, as a shell expects; a signal it was started with ignored
#           (nohup's HUP, a background job's INT) stays ignored for the whole
#           run -- qemu, which arms all three whatever it inherits, is
#           started with it blocked
#
# 🔑 --no-uart IS THE MACHINE WITH NO SERIAL PORT (#670).  -serial none, and
# QEMU then puts no 16550 at COM1 (hw/char/serial-isa.c creates one only for
# a -serial it was given) and an empty port reads all ones (system/ioport.c,
# unassigned_io_read()): what pavillion, omen and OMEGA are.  There is no wire
# to wait on or to compare with, so --wait-for is looked for ON THE SCREEN:
# the machine runs --poll seconds, is paused, and its screen dumped and read;
# where the text is, it stays paused, which is --freeze.  The pauses begin
# once a row of the kernel's is on the screen; before it the screen is read
# with the machine running, since under KVM a pause every --poll seconds kept
# SeaBIOS and GRUB from ever handing over (#1174).  A line the screen
# draws during -f's replay is there for a few tenths of a second, so a
# machine that went on running while each dump was read would scroll it away
# between two looks.  Exit 0 then means the --expect texts are on the screen.
#
# 🔑 --all-lines IS EVERY LINE OF A BOOT, not the last screenful (#661).  One
# screendump shows what is on the panel at the end, and the rows that scrolled
# away before it were never compared with anything.  So the screen is looked
# at every --poll seconds from the kernel's first line on the wire, the
# machine paused while each look is read, as --no-uart does, until --wait-for
# is on the wire; every row two looks in a row agreed on must be in the log,
# and each line of the log must have been seen, whole, on some look -- from
# the kernel's first line with -f, which draws what was printed before the
# screen existed, and without it from the line saying that went to COM1 only.
# A line no look caught is named: drawn and scrolled away between two looks,
# or never drawn, which a shorter --poll tells apart.  A line is matched by
# its text and not by where it was: one printed twice is credited by either
# copy and a wrapped tail by any equal row, so what is counted is distinct
# lines (#661's review).
#
# ⚠️ Under TCG.  The bare-metal image under KVM, paused every 10 ms from the
# kernel's first line, had drawn nothing on its screen after ten minutes;
# unpaused it reached the quiet census in seconds.  QEMU's and Linux's sources
# say why, though no run here has measured it: under KVM the 8254 lives in the
# host's kernel, and at every cont QEMU writes it back (KVM_SET_PIT2), which
# loads each channel's count again and starts it from nothing.  A countdown
# longer than one run slice never ends, and the kernel's self-tests wait on
# 8254 countdowns of 20 and 50 ms, with no bound, before the screen exists
# (#679).  TCG's 8254 counts on QEMU's virtual clock, which stops with the
# machine, so there a pause is invisible.
#
# --cdrom boots an image instead of the harness's disk: the one made for bare
# metal (#595), whose GRUB has no serial terminal and whose kernel has -f, so
# that what the screen shows is what a machine with no serial port shows.  The
# serial line is still captured, for the comparison: the kernel writes COM1
# whether or not anything listens.
#
# ⚠️ One run at a time, with the harness's own lock: two qemus on one machine
# manufacture each other's failures (run-x86_64.sh says why).

import argparse, collections, ctypes, fcntl, glob, os, re, select, signal
import socket, subprocess, sys, time

REPO = os.path.realpath(os.path.join(os.path.dirname(__file__), ".."))
LOCK = "/tmp/uros-x86_64-run.lock"
PR_SET_PDEATHSIG = 1		# prctl(2): a signal for when the parent dies

FONT_H = "uros/src/mach_kernel/device/fbcons_font.h"
# The kernel's first line, which boot.S says before anything else (#661).
KERNEL_FIRST = "UrMach x86-64: reached 32-bit multiboot entry"
# #1174: how --no-uart, which has no wire, knows the kernel's console is on
# the screen -- a row that begins as most of the kernel's lines do.
KERNEL_ROW = "UrMach x86-64: "
GRUB_CFG = "uros/src/mach_kernel/x86_64/boot/grub.cfg"
# What the kernel says once the screen exists, with -f and without it (#666).
F_DRAWN = "fbcons: -f: the "
COM1_ONLY = "went to COM1 only; -f draws them here"


def as_drawn(line, cols=0):
    """A line of the wire as the console draws it: its rows on a screen
    `cols' wide (0, one row however long), by fbcons_put() and
    fbcons_draw()'s rules -- a glyph past the last column goes to the next
    row first, \\r back to the row's first column, \\b back one within the
    row, \\t spaces to the next stop of eight and at least one (across a
    wrap, to the stop on the new row), any other control code nothing
    (#661's review, four rounds)."""
    rows, col = [[]], 0

    def put(ch):
        nonlocal col
        if cols and col >= cols:
            rows.append([])
            col = 0
        row = rows[-1]
        row.extend(" " * (col + 1 - len(row)))
        row[col] = ch
        col += 1
    for ch in line:
        if ch == "\r":
            col = 0
        elif ch == "\b":
            if col > 0:
                col -= 1
        elif ch == "\t":
            put(" ")
            while col % 8 and col != 0:
                put(" ")
        elif ord(ch) >= 0x20:
            put(ch)
    return ["".join(r).rstrip() for r in rows]


def rows_with(text, lines, cols):
    """How many of the screen's rows `text', folded, begins on.  It may go on
    to the row after, where the console goes past the last column (#1120):
    looked for a row at a time, a text that the screen wraps was on none, and
    the census's WRONG, of 162 characters, is on two rows of a screen of 160.
    Each row is taken with its blanks up to the width, so that a text goes on
    only from a row that is full."""
    screen = "".join(l.ljust(cols) for l in lines)
    on, at = set(), screen.find(text)
    while at >= 0:
        on.add(at // cols)
        at = screen.find(text, at + 1)
    return len(on)


# As many characters, and a row says which line of the wire it is.
TELLS = 20


def tell(lines):
    """The rows of a screen that say which line they are."""
    return [l.strip() for l in lines if len(l.strip()) >= TELLS]


def drawn_from(wire, cols):
    """The wire as a screen `cols' wide has it: its rows, and of each that says
    which line it is, the first and the last line of the wire that it is of."""
    rows, of = [], {}
    for n, line in enumerate(wire.split("\n")):
        for row in as_drawn(line, cols):
            rows.append(row)
            if len(row.strip()) >= TELLS:
                of.setdefault(row.strip(), [n, n])[1] = n
    return "\n".join(rows), of


def beside(text, shown, of, wire):
    """What a screen without `text' has of the lines round it (#1112): whether
    one that the wire said before it, and one that it said after it; None where
    the wire has not said it.  A line said on both sides tells neither.  Of a
    text said more than once, the last time that has both, or the last."""
    sides, at = None, wire.find(text)
    while at >= 0:
        n = wire.count("\n", 0, at)
        there = [of[l] for l in shown if l in of]
        sides = (any(last < n for _, last in there),
                 any(first > n for first, _ in there))
        if all(sides):
            break
        at = wire.find(text, at + 1)
    return sides


# A look: the screen's rows, how many of its cells are no glyph, its size, and
# the wire's half -- what it had said when the screen was taken, and what it has
# said by the time that the screen is read.  A text said between the two is not
# on that screen as a matter of course (#1112).
Look = collections.namedtuple("Look", "lines unknown cols rows said wire")


# How many looks at a screen that is not all drawn yet (#849): with --poll's
# 0.05 s, seven tenths of a second of the machine's time.
LOOKS = 20


def runs_on(look, poll):
    """How long the machine runs before that look, the second or a later one: a
    millisecond, in which a glyph is whole and some more are drawn, and twice as
    long each time, up to --poll.  In --poll a boot under KVM says more than the
    screen holds: what the first look had found half drawn was off it by the
    second, in two boots of two on omen (#849)."""
    return min(poll, 0.001 * 2 ** (look - 2))


# A kernel whose screen never opened says so, in one of these (#568, #567):
# the loader gave no framebuffer, fbcons_open() refused it, or a census --
# which runs only after fbcons_init() -- found none.  Not the halt's "no
# framebuffer was drawn on this boot": a kernel that dies before the screen
# exists says that too, and that is a boot that did not get there, not a
# screen that failed (#661's review, five rounds).
NEVER_OPENED = re.compile(r"[^\n]*(NO usable framebuffer from the loader|"
                          r"screen output is off|; no framebuffer \(#567\))"
                          r"[^\n]*")


# 🔴 TERM, HUP and INT are blocked from the start and looked at only where
# the run can stop cleanly -- each turn of a wait, after the disk is made --
# so none lands in the middle of taking the lock, starting qemu or giving
# them back, which a handler that raised could not promise however it was
# placed; the children get them back as they were (#661's review, eight
# rounds).  Filled by main(): a signal the run was started with ignored --
# nohup's HUP, a background job's INT -- stays ignored and is not a stop,
# since a blocked signal is pending on Linux even when ignored.
STOP = set()


def stop_asked(cont=True):
    """The stop the run was sent, in the words it says it with, or None;
    with cont false, TERM, HUP and INT only.

    🔴 And a stop it was continued from: SIGCONT, blocked with the others
    and pending once the run runs again (a Ctrl-Z and fg, a STOP and a
    CONT).  Every wait here is the wall clock's, so the time the run spent
    stopped passed for its sleeps, its budgets and its monitor's timeouts,
    and not -- or not as much -- for the machine: a settle, or the --poll
    between the two looks a row needs, came out as nothing (#661's review,
    eleven rounds).  What it saw may no longer say what the machine did, so
    it is a run not made -- even where the machine stood paused by the run
    itself, which this does not tell apart -- and the end of the script does
    not die by it.  One before the machine is started is dropped (main())."""
    pending = signal.sigpending()
    asked = pending & STOP
    if asked:
        return "stopped by " + " and ".join(
            sorted(signal.Signals(sig).name for sig in asked))
    if cont and signal.SIGCONT in pending:
        return ("stopped and continued (SIGCONT): its waits are the wall "
                "clock's, and the time it was stopped may have passed for them "
                "and not for the machine, so what it saw may no longer say "
                "what the machine did -- run it again")
    return None


def stop_if_asked(cont=True):
    """A run asked to stop leaves from here, the way every other end does:
    a SystemExit, which the run's own handlers turn into 2 and its finally
    into a clean exit; the end of the script then dies by the signal."""
    asked = stop_asked(cont)
    if asked:
        raise SystemExit(asked)


def stopped_or(e):
    """What a run that broke on `e' says: the stop it was sent, if one is
    pending, since `e' is then its consequence -- qemu gone, the monitor
    closed under the run (#661's review, nine rounds)."""
    return stop_asked() or e


def lock_owner():
    """The lock as this run made it: its directory's device, inode and
    change time, which a lock removed and made again does not share even
    where the inode comes back.  Nothing writes inside it."""
    st = os.stat(LOCK)
    return (st.st_dev, st.st_ino, st.st_ctime_ns)


class NotOurLock(Exception):
    """The lock was not the run's any more when the run ended."""


NOT_OUR_LOCK = (f"the lock was not this run's any more when it ended -- "
                f"removed by hand, perhaps taken by another run since "
                f"({LOCK}): left as it is, and the run did not hold the "
                f"machine alone")


def give_lock_back(mine):
    """The lock removed only while it is still the one this run made, and
    whether it was: one removed by hand and taken again -- by run-x86_64.sh,
    say -- is the other run's, and removing it let a third run in under it
    (#661's review, eleven rounds)."""
    try:
        if lock_owner() != mine:
            return False
    except FileNotFoundError:
        return False
    os.rmdir(LOCK)
    return True


def say_last(msg):
    """msg on stderr after whatever stdout holds, so that a log taking both
    reads in the order things happened; nothing if neither can be written
    now (#661's review, eleven rounds)."""
    try:
        if sys.stdout is not None:
            sys.stdout.flush()
    except OSError:
        pass
    try:
        print(msg, file=sys.stderr)
    except OSError:
        pass


def child_signals():
    """In a child, between fork and exec: the run's stop signals back to
    their default and unblocked, so make-disk and qemu answer them as they
    always have, and one pending here kills the child before exec instead
    of raising in Python's handler inherited by the fork."""
    for sig in STOP:
        signal.signal(sig, signal.SIG_DFL)
    signal.pthread_sigmask(signal.SIG_UNBLOCK, STOP | {signal.SIGCONT})


def qemu_signals(parent):
    """qemu's child_signals(), and the signals the run was started with
    ignored blocked (#661's review, ten rounds).  QEMU arms INT, HUP and
    TERM whatever it was started with (os_setup_signal_handling() in
    os-posix.c), so the hangup nohup ignores, or a job's INT, stopped the
    machine under the run; blocked, it never reaches QEMU's handler.  qemu
    stays in the run's job, where a Ctrl-Z stops the machine with the run:
    in a session of its own (fa652184) the guest ran on, unwatched, while
    the run was stopped.  And KILL when the run dies without giving qemu
    back, which no mask holds off."""
    child_signals()
    signal.pthread_sigmask(signal.SIG_BLOCK,
                           {signal.SIGTERM, signal.SIGHUP, signal.SIGINT} - STOP)
    ctypes.CDLL(None).prctl(PR_SET_PDEATHSIG, ctypes.c_ulong(signal.SIGKILL))
    if os.getppid() != parent:		# the run died before the line above
        os._exit(1)


def entry_has_f(entry):
    """Whether grub.cfg's entry `entry' (from 0) gives the kernel -f, read by
    bootarg.c's rule: a letter counts inside a word that begins with a dash.
    None if there is no such entry."""
    blocks = re.split(r"^menuentry ", open(os.path.join(REPO, GRUB_CFG)).read(),
                      flags=re.M)[1:]
    if entry < 0 or entry >= len(blocks):
        return None
    for line in blocks[entry].splitlines():
        words = line.split()
        if words[:1] == ["multiboot2"]:
            return any(w.startswith("-") and "f" in w[1:] for w in words[2:])
    return False
GLYPH_W, GLYPH_H = 8, 16


def load_font(path):
    """The kernel's own table, parsed rather than reimplemented."""
    text = open(path).read()
    text = text[:text.index("fbcons_font_unicode[]")]
    rows = re.findall(r"\{((?:\s*0x[0-9a-fA-F]{2}\s*,?){16})\}", text)
    if len(rows) != 256:
        raise SystemExit(f"fbcons-readback: {path} gave {len(rows)} glyphs, "
                         f"expected 256 — the font's shape changed and this "
                         f"parser has to change with it")
    font = []
    for r in rows:
        font.append(tuple(int(b, 16) for b in re.findall(r"0x([0-9a-fA-F]{2})", r)))
    return font


def load_map(path):
    """What each glyph is (#661): the font's Unicode table, code point ->
    glyph, for every code point above ASCII.  Parsed, like the glyphs."""
    text = open(path).read()
    text = text[text.index("fbcons_font_unicode[]"):]
    table = {int(cp, 16): int(g, 16) for cp, g in
             re.findall(r"\{ 0x([0-9a-f]{4,6}), 0x([0-9a-f]{2}) \}", text)}
    if 0x2014 not in table:
        raise SystemExit(f"fbcons-readback: {path} gave {len(table)} code "
                         f"points and no em dash — the table's shape changed "
                         f"and this parser has to change with it")
    return table


def reading(font, table):
    """What each bitmap reads as, and how a character of the log is read.

    A bitmap is read as ASCII where ASCII draws it, else as the highest code
    point the table gives it -- U+2500 for 0xC4, which the em dash also is,
    and U+FFFD for 0xFE, the replacement -- and a blank one as a space.  A
    character of the log is read as the bitmap it would be drawn with, so
    both sides of the comparison go through the one table.  One with no glyph
    stays as it is, and matches nothing on the screen."""
    by_bitmap = {tuple([0] * GLYPH_H): " "}
    for g in range(0x20, 0x7F):
        by_bitmap.setdefault(tuple(font[g]), chr(g))
    for cp, g in sorted(table.items(), reverse=True):
        by_bitmap.setdefault(tuple(font[g]), chr(cp))
    for g in range(256):
        by_bitmap.setdefault(tuple(font[g]), chr(g))

    def fold(text):
        out = []
        for ch in text:
            o = ord(ch)
            g = o if 0x20 <= o <= 0x7F else table.get(o)
            out.append(ch if g is None else by_bitmap[tuple(font[g])])
        return "".join(out)
    return by_bitmap, fold


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        raise SystemExit("fbcons-readback: the screendump is not a P6 PPM")
    # header: P6 <w> <h> <maxval>, whitespace separated, comments allowed
    fields, i = [], 2
    while len(fields) < 3:
        while i < len(data) and data[i : i + 1].isspace():
            i += 1
        if data[i : i + 1] == b"#":
            while data[i : i + 1] not in (b"\n", b""):
                i += 1
            continue
        j = i
        while j < len(data) and not data[j : j + 1].isspace():
            j += 1
        fields.append(int(data[i:j]))
        i = j
    i += 1
    w, h, _maxval = fields
    # A dump cut short is refused here: lit_pixels() would pad it with dark
    # pixels, and its missing rows would read as a blank part of the screen.
    if len(data) - i < w * h * 3:
        raise SystemExit(f"fbcons-readback: the screendump holds "
                         f"{len(data) - i} bytes of pixels, not the "
                         f"{w * h * 3} of a {w}x{h} screen")
    return w, h, data[i : i + w * h * 3]


# White on black: a pixel is foreground when any of its channels is above
# 127.  The test is made by bytes.translate() on each channel and an OR of the
# three, in C, and not by a loop over every pixel: --no-uart reads the screen
# again and again while the machine is paused (#670).  On a 160x50 screen the
# loop took 0.29 s a dump and this takes 0.07 s, giving the same rows.
_LIT = bytes(0 if v <= 127 else 1 for v in range(256))
# Eight such flags, leftmost pixel first, back to the byte the font stores.
_PACK = {bytes((v >> (7 - i)) & 1 for i in range(8)): v for v in range(256)}


def lit_pixels(w, h, pix):
    """One byte per pixel, 1 where any channel is lit."""
    chans = [int.from_bytes(pix[k::3].translate(_LIT), "big") for k in range(3)]
    return (chans[0] | chans[1] | chans[2]).to_bytes(w * h, "big")


def cell_to_char(lit, w, col, row, by_bitmap):
    """Turn one 8x16 cell back into what its glyph is, or None."""
    bits = []
    for gy in range(GLYPH_H):
        o = (row * GLYPH_H + gy) * w + col * GLYPH_W
        bits.append(_PACK[lit[o : o + GLYPH_W]])
    return by_bitmap.get(tuple(bits))


def screen_lines(ppm, by_bitmap, mark="?"):
    w, h, pix = read_ppm(ppm)
    lit = lit_pixels(w, h, pix)
    # 🔴 AND THE BLANK GLYPH IS A SPACE, said explicitly, by reading().
    #
    # Several codes draw nothing at all, and the lowest of them is 0x00 -- so
    # taking the first match turned every untouched cell into a NUL, which
    # rstrip() does not strip and no log line contains.  Every row then failed
    # the comparison below for a reason that was entirely this script's: the
    # first shape of it reported fifty disagreements on a screen that was
    # correct.
    #
    # 🔑 CHARACTERS, not bytes (#661).  Until the console decoded UTF-8 an em
    # dash was three glyphs, one a byte, and a row was read back as bytes and
    # decoded; that made a screen showing "ÔÇö" agree with a wire saying "—",
    # and is why this script never saw it.  A cell is a glyph now, and a glyph
    # is what the table says it is.
    cols, rows = w // GLYPH_W, h // GLYPH_H
    out, unknown = [], 0
    for r in range(rows):
        line = []
        for c in range(cols):
            ch = cell_to_char(lit, w, c, r, by_bitmap)
            if ch is None:
                unknown += 1
                ch = mark
            line.append(ch)
        out.append("".join(line).rstrip())
    return out, unknown, cols, rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=os.environ.get(
        "UROS_BUILD_DIR", os.path.join(REPO, "uros/build-x86_64")))
    # #1120: an entry that says --wait-for's default.  It was 6, -F's, which
    # has another test to end before that.
    ap.add_argument("--entry", type=int, default=0)
    ap.add_argument("--kvm", action="store_true")
    ap.add_argument("--smp", type=int, default=1)
    ap.add_argument("--wait-for", default="boot_probe:",
                    help="serial text to wait for before the screendump")
    ap.add_argument("--send", default=None,
                    help="bytes to type at the console once --wait-for is "
                         "seen, before the screendump; \\x escapes allowed "
                         "(the debugger's door is \\x1c)")
    ap.add_argument("--then-wait-for", default=None,
                    help="serial text to wait for after --send, looked for in "
                         "what comes after the typing")
    ap.add_argument("--budget", type=float, default=120.0)
    ap.add_argument("--settle", type=float, default=None,
                    help="seconds to let the machine run after the marker "
                         "(and after --send) before the screen is dumped, "
                         "1.5 unless given; the screen is where a kernel "
                         "whose serial line has stopped still says what it "
                         "did (#538)")
    ap.add_argument("--out", default=None, help="where to leave the dump")
    ap.add_argument("--freeze", action="store_true",
                    help="stop the machine as the last byte of --wait-for "
                         "comes, so the screen is dumped as it was then: a "
                         "screen that goes on scrolling loses what it drew a "
                         "moment ago (#666, #1112).  It is let go for --poll "
                         "seconds at a time, at the most, while a glyph is "
                         "half drawn, or what is asked for is not on the "
                         "screen yet (#849)")
    ap.add_argument("--expect", action="append", default=[],
                    help="text that must be ON THE SCREEN; may be given more "
                         "than once.  Matching the serial log says the panel "
                         "and the wire agree, not that the panel shows a "
                         "given line (#666).  One that the screen has moved "
                         "on from is not judged, 2, and so with --absent and "
                         "--once (#1112)")
    ap.add_argument("--absent", action="append", default=[],
                    help="text that must be ON THE WIRE and NOT ON THE "
                         "SCREEN; may be given more than once.  A line the "
                         "kernel prints for its log only (#920): on the "
                         "wire first, or its absence from the screen would "
                         "prove nothing")
    ap.add_argument("--once", action="append", default=[],
                    help="text that must be ON THE WIRE and on exactly ONE "
                         "row of the screen; may be given more than once.  "
                         "A line one writer printed, drawn by two roads, is "
                         "on two rows, and one road losing it leaves none "
                         "(#1103)")
    ap.add_argument("--no-uart", action="store_true",
                    help="boot with no UART at COM1 (-serial none), as on a "
                         "machine without a serial port: --wait-for is looked "
                         "for on the screen, with the machine paused while "
                         "each dump is read (#670)")
    ap.add_argument("--poll", type=float, default=0.05,
                    help="the seconds the machine runs between two looks at "
                         "its screen: with --no-uart and --all-lines, and "
                         "wherever the first look finds it half drawn")
    ap.add_argument("--all-lines", action="store_true",
                    help="look at the screen through the whole boot, until "
                         "--wait-for is on the wire, and require every row "
                         "two looks agreed on to be in the log and every line "
                         "of the log to have been seen (#661); under TCG, "
                         "the header says why")
    ap.add_argument("--cdrom", default=None,
                    help="boot this image instead of the harness's disk -- "
                         "the bare-metal one (#595); --entry is then its "
                         "GRUB's business")
    a = ap.parse_args()
    STOP.update(sig for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT)
                if signal.getsignal(sig) != signal.SIG_IGN)
    signal.pthread_sigmask(signal.SIG_BLOCK, STOP | {signal.SIGCONT})
    # #1120: an option that the run would not have looked at is refused, or
    # its caller reads a verdict on what was not asked.
    if a.no_uart and a.send is not None:
        ap.error("--send types at the serial line, and --no-uart has none")
    if a.then_wait_for is not None and a.send is None:
        ap.error("--then-wait-for waits for the answer to what --send types, "
                 "and there is no --send")
    if a.freeze and a.send is not None:
        ap.error("--send types at a machine that runs, and --freeze has "
                 "stopped it by then")
    if a.settle is None:
        a.settle = 1.5
    elif a.freeze or a.no_uart or a.all_lines:
        ap.error("--settle lets the machine run on before the one look, and "
                 "--freeze, --no-uart and --all-lines stop it")
    if a.expect and a.all_lines:
        ap.error("--expect asks one look at the screen, and is not given with "
                 "--all-lines, which compares every line of the boot")
    if a.absent and (a.no_uart or a.all_lines):
        ap.error("--absent asks the wire for a line before the screen, and "
                 "is not given with --no-uart, which has no wire, or with "
                 "--all-lines, which compares every line")
    if a.once and (a.no_uart or a.all_lines):
        ap.error("--once asks the wire for a line before the screen, and "
                 "is not given with --no-uart, which has no wire, or with "
                 "--all-lines, which compares every line")
    if a.all_lines and (a.no_uart or a.send is not None or a.freeze):
        ap.error("--all-lines compares the whole boot with the serial line, "
                 "and is not given with --no-uart, --send or --freeze")
    if a.all_lines and a.kvm:
        ap.error("--all-lines stops the machine between looks, and under KVM "
                 "every resume starts the in-kernel 8254's countdowns again, "
                 "so a boot waiting on one never gets past it (the header's "
                 "warning, #679): run it under TCG")

    build = os.path.realpath(a.build)
    out = a.out or build
    kernel = os.path.join(build, "export/uros/boot/mach_kernel")
    if not os.path.exists(kernel):
        print(f"fbcons-readback: no kernel at {kernel}", file=sys.stderr)
        return 2

    if a.cdrom is not None and not os.path.exists(a.cdrom):
        print(f"fbcons-readback: no image at {a.cdrom}", file=sys.stderr)
        return 2

    # The lock before the disk, as run-x86_64.sh takes it: made first, the
    # disk was remade under a harness run that held the lock, whose
    # xfile-verify then read a blank image (#661's review, seven rounds).
    try:
        os.mkdir(LOCK)
    except FileExistsError:
        print(f"fbcons-readback: another run is in flight ({LOCK}) — refusing "
              f"to interleave", file=sys.stderr)
        return 2
    mine = lock_owner()
    # #1130: and no run in a slot beside it -- asked once the lock is held, as
    # run-x86_64.sh asks, so that the two kinds of run never both go.
    slots = sorted(glob.glob(LOCK + ".slot-*"))
    if slots:
        os.rmdir(LOCK)
        print(f"fbcons-readback: a run in a slot is in flight ({slots[0]}) — "
              f"refusing to take the machine", file=sys.stderr)
        return 2

    # Nothing below has looked at a screen yet, so whatever breaks here is a
    # run that could not be made, 2 -- a parser's refusal, a grub.cfg that
    # cannot be read, a disk that could not be made, a stop asked for -- and
    # not 1, which says the screen disagreed (#661's review, three rounds).
    try:
        font = load_font(os.path.join(REPO, FONT_H))
        by_bitmap, fold = reading(font, load_map(os.path.join(REPO, FONT_H)))
        # The bare-metal image's kernel has -f (#595); an entry says it in
        # grub.cfg, which make-disk-x86_64.sh writes as it is.
        want_f = True if a.cdrom is not None else entry_has_f(a.entry)
        if want_f is None:
            raise ValueError(f"grub.cfg has no entry {a.entry}")
        if a.cdrom is None:
            env = dict(os.environ, UROS_BUILD_DIR=build,
                       UROS_X86_64_BOOT_ENTRY=str(a.entry))
            subprocess.run(
                [os.path.join(REPO, "scripts/make-disk-x86_64.sh")],
                env=env, check=True, preexec_fn=child_signals,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # TERM, HUP and INT: a stop and continue before there is a machine
        # has shortened no wait the verdict rests on, and is dropped just
        # before qemu starts (#661's review, twelve and thirteen rounds).
        stop_if_asked(cont=False)
    except (OSError, SystemExit, ValueError, subprocess.SubprocessError) as e:
        # The lock first: a print to a pipe or a terminal the same signal
        # took away fails, and left it behind (#661's review, eight rounds).
        try:
            ours = give_lock_back(mine)
        except OSError:
            ours = True
        try:
            print(f"fbcons-readback: the experiment could not be set up: {e}",
                  file=sys.stderr)
        except OSError:
            pass
        if not ours:			# said, as the run's end says it
            say_last(f"fbcons-readback: {NOT_OUR_LOCK}")
        return 2

    mon = f"/tmp/uros-fbcons-{os.getpid()}.mon"
    # 🔑 A PIPE AND NOT A FILE, because a screen that only ever shows a boot
    # tests one of the three places this console has to work.  The debugger's
    # prompt and a panic's last line are the other two, and reaching the first
    # of them means being able to TYPE at the machine.
    fifo = f"/tmp/uros-fbcons-{os.getpid()}.fifo"
    fd_out = fd_in = None

    def unstart(e):
        """🔴 A start that failed after the lock takes the lock and the
        fifos with it: left behind, the lock refused every later run of the
        harness until somebody removed it by hand (#661's review, three
        rounds)."""
        for fd in (fd_out, fd_in):
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
        for path in (fifo + ".in", fifo + ".out"):
            try:
                os.unlink(path)
            except OSError:
                pass
        try:
            ours = give_lock_back(mine)
        except OSError:
            ours = True
        try:
            print(f"fbcons-readback: the experiment could not start: {e}",
                  file=sys.stderr)
        except OSError:
            pass
        if not ours:
            say_last(f"fbcons-readback: {NOT_OUR_LOCK}")
        return 2

    try:
        for end in (".in", ".out"):
            try:
                os.unlink(fifo + end)
            except FileNotFoundError:
                pass
            os.mkfifo(fifo + end)
    except (OSError, SystemExit) as e:
        return unstart(e)
    log = os.path.join(out, "fbcons-readback.log")
    ppm = os.path.join(out, "fbcons-readback.ppm")
    for p in (log, ppm):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass
        except (OSError, SystemExit) as e:
            return unstart(e)

    if a.cdrom is not None:
        disks = ["-cdrom", os.path.realpath(a.cdrom), "-boot", "d"]
    else:
        disks = [
            "-drive", f"file={build}/disk-x86_64.img,if=none,id=urosdisk,"
                      f"format=raw",
            "-device", "virtio-blk-pci,drive=urosdisk,bootindex=0",
            "-device", "ich9-ahci,id=ahci0",
            "-drive", f"file={build}/disk-x86_64-ahci.img,if=none,"
                      f"id=ahcidisk0,format=raw",
            "-device", "ide-hd,drive=ahcidisk0,bus=ahci0.0,bootindex=1",
            "-drive", f"file={build}/disk-x86_64-ahci2.img,if=none,"
                      f"id=ahcidisk1,format=raw",
            "-device", "ide-hd,drive=ahcidisk1,bus=ahci0.1,bootindex=2"]
    argv = ["qemu-system-x86_64", "-cpu", "max", "-m", "512M",
            "-smp", str(a.smp)] + disks + [
            "-vga", "std", "-display", "none",
            "-serial", "none" if a.no_uart else f"pipe:{fifo}",
            "-monitor", f"unix:{mon},server=on,wait=off", "-no-reboot"]
    if a.kvm:
        argv.insert(1, "-enable-kvm")

    # The reader opens first and non-blocking, so neither side waits for the
    # other; qemu opens its ends O_RDWR and never waits either.
    try:
        fd_out = os.open(fifo + ".out", os.O_RDONLY | os.O_NONBLOCK)
        fcntl.fcntl(fd_out, 1031, 1 << 20)	# F_SETPIPE_SZ: a whole boot
        fd_in = os.open(fifo + ".in", os.O_RDWR | os.O_NONBLOCK)
        parent = os.getpid()
        # A stop and continue so far is dropped: there is no machine yet,
        # and none of the waits the verdict rests on has begun.  Here and not
        # after the disk, which left the fifos' few milliseconds, where one
        # still ended the run (#661's review, thirteen rounds).
        signal.sigtimedwait({signal.SIGCONT}, 0)
        q = subprocess.Popen(argv, stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL,
                             stderr=subprocess.PIPE, text=True,
                             preexec_fn=lambda: qemu_signals(parent))
    except (OSError, ValueError, SystemExit,
            subprocess.SubprocessError) as e:
        return unstart(e)
    rc = 2
    serial_raw = bytearray()

    def drain():
        """What the wire carried since the last time, kept."""
        try:
            while True:
                chunk = os.read(fd_out, 65536)
                if not chunk:
                    break
                serial_raw.extend(chunk)
        except BlockingIOError:
            pass
        except OSError:
            pass

    def pump(since=0):
        """What the wire carried, from its byte `since'."""
        drain()
        return serial_raw[since:].decode(errors="replace")

    def keep_wire():
        """What the wire carried, in the log, and its place: of a boot that
        did not get where it was waited for, all there is to say why
        (#1120)."""
        open(log, "w").write(pump())
        return f"its log is {log}"

    def wait_for(text, budget, since=0):
        """Whether the wire says `text' after its byte `since', within `budget'
        seconds: known as its last byte comes.  A look at the wire every 20 ms
        knew it up to 20 ms later, and in that time a boot under KVM can say
        more than the screen holds (#1112).  What was read is not looked at
        again: the wire wakes this up some thousands of times in a boot."""
        want, end, at = text.encode(), time.time() + budget, since
        while True:
            gone = q.poll() is not None
            drain()
            if serial_raw.find(want, max(since, at - len(want))) >= 0:
                return True
            at = len(serial_raw)
            stop_if_asked()		# a qemu gone is the stop's doing
            left = end - time.time()
            if gone or left <= 0:
                return False
            select.select([fd_out], [], [], min(left, 0.25))

    def hmp(m, cmd=None):
        """A monitor command, and its answer up to the next prompt: a
        screendump is on disk when the prompt comes back."""
        if cmd is not None:
            m.sendall(cmd.encode() + b"\n")
        buf = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            chunk = m.recv(65536)
            if not chunk:
                raise OSError("the monitor closed")
            buf += chunk
        return buf

    def monitor(end):
        """The monitor, at its first prompt; None if qemu, or the time, ended
        before it was there."""
        m = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        m.settimeout(30.0)
        while True:
            try:
                m.connect(mon)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.time() > end or q.poll() is not None:
                    m.close()
                    stop_if_asked()
                    return None
                time.sleep(0.05)
                stop_if_asked()
        hmp(m)				# the banner, up to the first prompt
        return m

    def screen_wait_for(text, budget):
        """--no-uart: run, pause, read the screen; left paused where the
        text is (#670).

        🔑 Paused only once a row of the kernel's is on the screen (#1174).
        Before it the panel is the firmware's and the loader's, with nothing
        to read, and under KVM a pause every --poll seconds kept SeaBIOS and
        GRUB from ever handing over: 670-uart-presence-skipped's fixed arm
        stayed at "Booting from Hard Disk..." for all of its 400 s on omen,
        pavillion and OMEGA, where the same machine unpaused, or paused from
        its tenth second on, reached the kernel's console in seconds.  Every
        cont starts the 8254 again, as watch() says of GRUB's calibration.
        So until then the screen is dumped and read with the machine running.
        fbcons draws its first row after the kernel's own measures against
        the 8254 are done -- the TSC and the local APIC timer are measured
        before fbcons_open() -- and from that look on each look is paused, the
        first at once, so that a line of -f's replay is not scrolled away
        between the look that saw the console and the first pause."""
        end = time.time() + budget
        m = monitor(end)
        if m is None:
            return False
        try:
            last = None
            console = False
            while time.time() < end and q.poll() is None and not console:
                time.sleep(a.poll)
                stop_if_asked()
                hmp(m, f"screendump {ppm}")
                raw = open(ppm, "rb").read()
                if raw != last:
                    last = raw
                    console = any(l.startswith(fold(KERNEL_ROW))
                                  for l in screen_lines(ppm, by_bitmap)[0])
            last = None
            first = True
            while time.time() < end and q.poll() is None:
                if not first:
                    time.sleep(a.poll)
                first = False
                stop_if_asked()
                hmp(m, "stop")
                hmp(m, f"screendump {ppm}")
                raw = open(ppm, "rb").read()
                if raw != last:
                    last = raw
                    lines, _unk, cols, _rows = screen_lines(ppm, by_bitmap)
                    if rows_with(fold(text), lines, cols):
                        return True
                hmp(m, "cont")
            stop_if_asked()
            return False
        finally:
            m.close()

    def watch(text, budget):
        """--all-lines: run, pause, look, keeping every row seen, until
        text is on the wire (#661).  The wire is read while the machine is
        paused, before its screen is.

        🔑 Only once the wire has the kernel's first line.  Before it the
        panel is the firmware's and the loader's -- SeaBIOS's text mode,
        QEMU's own "Guest has not initialized the display" -- and the first
        shape of this read them as rows the wire never had.  The loader sets
        the kernel's graphics mode before it jumps, so from that line on the
        screen is black or the kernel's.  Not fbcons_open()'s line: it goes
        through the console's ring and can reach the wire after -f's replay
        has drawn and scrolled away the lines before it.  Nor is the machine
        paused before it: there is nothing to look at, and under KVM a pause
        every 10 ms kept SeaBIOS and GRUB from ever handing over (20 minutes,
        49 MB of the guest's memory touched), where the same image booted
        unpaused in seconds: GRUB calibrates the TSC on a 55 ms countdown of
        the 8254, which every cont starts again, as the header's ⚠️ says of
        the kernel's (read in GRUB's sources, not measured).

        🔑 And a row is judged only when two looks in a row show it.  A pause
        can fall inside a scroll, which rewrites the screen row by row, or
        inside a glyph: what that look shows is half of two lines, true for
        a moment and in no log.  So more looks are taken after the one that
        found the text, further and further apart: LOOKS of them, since what
        the wire had by then is drawn after it (#849).

        🔴 The lines a look must have seen are the wire's up to that look,
        and no further: those after it were printed while nothing looked.
        The first shape of this let the machine run --settle seconds and
        looked once, and with the text in the middle of a boot it asked for
        a second and a half of lines that one look could not hold."""
        seen, stable, prev = {}, set(), set()
        looks, skipped, cols, late = 0, 0, None, None
        end = time.time() + budget
        m = monitor(end)
        if m is None:
            return False, seen, stable, looks, skipped, cols, 0, late

        def look():
            nonlocal prev, looks, cols
            hmp(m, f"screendump {ppm}")
            lines, _unk, cols, _rows = screen_lines(ppm, by_bitmap, "\0")
            looks += 1
            now = {l for l in lines if l.strip()}
            for l in now:
                seen.setdefault(l, looks)
            stable.update(now & prev)
            prev = now
            return rows_with(fold(text), lines, cols) > 0
        try:
            while time.time() < end and q.poll() is None:
                time.sleep(a.poll)
                stop_if_asked()
                if KERNEL_FIRST not in pump():
                    skipped += 1
                    continue
                hmp(m, "stop")
                wire = pump()
                on = look()
                if text in wire:
                    for n in range(LOOKS + 1):
                        if n > 0:
                            hmp(m, "cont")
                            time.sleep(runs_on(n + 1, a.poll))
                            stop_if_asked()
                            hmp(m, "stop")
                            on = look()
                        if late is None and on:
                            late = n
                    return (True, seen, stable, looks, skipped, cols,
                            len(wire), late)
                hmp(m, "cont")
            stop_if_asked()
            return False, seen, stable, looks, skipped, cols, 0, late
        finally:
            m.close()

    def look_at(m):
        said = len(pump())
        hmp(m, f"screendump {ppm}")
        lines, unknown, cols, rows = screen_lines(ppm, by_bitmap)
        wire = fold(pump())
        return Look(lines, unknown, cols, rows, wire[:said], wire)

    def looks_at(m):
        """The looks at the screen, up to the one that says all that is asked
        or the last of LOOKS, and what they say (#849, #1112; the header).

        A look with a glyph half drawn says nothing.  Of the others:
          - a row that the wire has not may be one drawn half way over what
            stood there, so it is looked at again, and one look with no such
            row says that the screen and the wire agree;
          - a text is found on any look.  What is not found is `missing' if a
            look could have shown it: one that has a line of the wire from
            before the text and one from after it, or, for what must be
            absent, one that has every --expect.  At a stopped machine that is
            not the end of it, the painter being perhaps at its row: it is
            looked for on the looks that are left;
          - and `sides' is what the last look has of the lines round it."""
        paused = a.freeze or a.no_uart
        asked = a.expect + a.absent + a.once
        found, missing, sides = dict.fromkeys(asked, 0), set(), {}
        look, half, strays, enough = None, 0, None, False
        m = m or monitor(time.time() + 10.0)
        if m is None:
            raise OSError("qemu is gone, and its monitor with it")
        try:
            for n in range(1, LOOKS + 1):
                if n > 1:
                    if paused:
                        hmp(m, "cont")
                    time.sleep(runs_on(n, a.poll))
                    stop_if_asked()
                    if paused:
                        hmp(m, "stop")
                last = look_at(m)
                if last.unknown:
                    half += 1
                    continue
                shown = tell(last.lines)
                serial, of = drawn_from(last.wire, last.cols)
                if strays != []:
                    strays = [] if a.no_uart else [l for l in shown
                                                   if l not in serial]
                if not enough:
                    look = last
                    on = {t: rows_with(fold(t), look.lines, look.cols)
                          for t in asked}
                    there = bool(a.expect) and all(on[t] for t in a.expect)
                    for t in asked:
                        found[t] = max(found[t], on[t])
                        if on[t]:
                            continue
                        sides[t] = beside(fold(t), shown, of, look.said)
                        if sides[t] and (all(sides[t]) or there):
                            missing.add(t)
                    if (any(on[t] for t in a.absent)
                            or any(on[t] > 1 for t in a.once)):
                        break		# no later look takes that back
                    enough = (all(found[t] for t in a.expect + a.once)
                              and missing.issuperset(a.absent)
                              and (there or not paused
                                   or not (a.absent or a.once)))
                if enough and not strays:
                    break
        finally:
            m.close()
        # The last look had its time: what came before the text is there, and
        # it is not.
        missing.update(t for t in asked if sides.get(t) and sides[t][0])
        return look or last, n, half, strays or [], found, missing, sides

    def every_line():
        """--all-lines' verdict: every row two looks agreed on is in the
        log, and every line of the log was seen (#661)."""
        # The instrument breaking is not the screen disagreeing: a monitor
        # that closed or timed out, or a screendump cut short, is a run that
        # could not be made (#661's review).
        try:
            found, seen, stable, looks, skipped, cols, upto, late = watch(
                a.wait_for, a.budget)
        except (OSError, SystemExit, ValueError) as e:
            print(f"fbcons-readback: the looks could not go on: "
                  f"{stopped_or(e)}", file=sys.stderr)
            return 2
        raw = pump()
        open(log, "w").write(raw)
        if not found:
            # Waiting for a line only a screen prints, a screen that never
            # opened is still a blank screen (#661's review, four rounds).
            off = NEVER_OPENED.search(raw)
            if off:
                print(f"fbcons-readback: THE SCREEN NEVER OPENED — "
                      f"{off.group(0).strip()}")
                return 1
            print(f"fbcons-readback: never saw {a.wait_for!r} on the serial "
                  f"line in {a.budget:.0f}s, after {looks} looks at the "
                  f"screen — the boot did not get there", file=sys.stderr)
            return 2
        # As the screen draws it, on this side too (#661's review).
        serial, _ = drawn_from(fold(raw), cols)
        unknown = [l for l in stable if "\0" in l]
        only = [l for l in stable if "\0" not in l and l.strip() not in serial]
        # Each line the wire finished, as the screen draws it (as_drawn():
        # an escape is dropped and what follows it drawn, this console having
        # no terminal's sequences), and cut at the screen's width where it
        # wraps.
        missed, nlines, distinct = [], 0, set()
        looked = fold(raw[:upto])
        start = looked.find(KERNEL_FIRST)
        # 🔑 Whether the boot has -f is the caller's to say -- its grub.cfg
        # entry, or the bare-metal image, which has it -- and the kernel's
        # lines must agree: a kernel that lost -f says what went to COM1 only,
        # and taking that from the kernel passed it (#661's review, two
        # rounds).  With -f every line from the kernel's first is required;
        # without it, from the line that says what went to COM1 only.
        com1 = looked.find(COM1_ONLY, start)
        drawn_early = looked.find(F_DRAWN, start)
        if want_f and com1 >= 0:
            print(f"fbcons-readback: the boot gives the kernel -f, and the "
                  f"kernel says what it printed before the screen existed "
                  f"went to COM1 only — the screen never drew it")
            return 1
        if not want_f and drawn_early >= 0:
            print(f"fbcons-readback: the boot does not give the kernel -f, and "
                  f"the kernel says it drew what came before the screen")
            return 1
        if want_f and drawn_early < 0 or not want_f and com1 < 0:
            # A screen that never opened is a blank screen, not a look taken
            # too soon (#661's review, three rounds).
            off = NEVER_OPENED.search(raw)
            if off:
                print(f"fbcons-readback: THE SCREEN NEVER OPENED — "
                      f"{off.group(0).strip()}")
                return 1
            print(f"fbcons-readback: {a.wait_for!r} was on the wire before the "
                  f"screen existed, so nothing could be compared yet: wait for "
                  f"a line printed after it", file=sys.stderr)
            return 2
        if not want_f:
            start = looked.rfind("\n", 0, com1) + 1
        for w in looked[start:].split("\n")[:-1]:
            pieces = as_drawn(w, cols)
            if not any(pieces):
                continue
            nlines += 1
            distinct.add(tuple(pieces))
            if not all(p == "" or p in seen for p in pieces):
                missed.append(as_drawn(w)[0])
        if nlines == 0 and not only and not unknown:
            print(f"fbcons-readback: no line of the serial log was there to "
                  f"compare, up to {a.wait_for!r}: wait for a later line",
                  file=sys.stderr)
            return 2
        print(f"fbcons-readback: --all-lines: {looks} looks at the screen, "
              f"the machine run {a.poll} s between two, from the kernel's "
              f"first line ({skipped} polls before it); {len(seen)} distinct "
              f"rows seen, {len(stable)} of them in two looks in a row, "
              f"{len(seen) - len(stable)} caught once (a scroll or a line "
              f"under way, or gone by the next look)")
        print(f"fbcons-readback: --all-lines: {a.wait_for!r} was "
              + ("on no row of the screen by the last look" if late is None
                 else f"on the screen {late} looks after it was on the wire"))
        if unknown:
            print(f"fbcons-readback: {len(unknown)} rows two looks agreed on "
                  f"hold cells that are not a glyph of this font:")
            for l in unknown[:5]:
                print(f"  not a glyph | {l.replace(chr(0), '?')}")
        if only:
            print(f"fbcons-readback: {len(only)} of {len(stable)} rows two "
                  f"looks agreed on are NOT in the serial log — the screen "
                  f"and the wire disagree:")
            for l in only[:5]:
                print(f"  only on screen | {l}")
        if missed:
            print(f"fbcons-readback: {len(missed)} of {nlines} lines of the "
                  f"serial log were NEVER SEEN whole on the screen — drawn "
                  f"and scrolled away between two looks, or not drawn: a "
                  f"shorter --poll tells which:")
            for l in missed[:5]:
                print(f"  only on the wire | {l}")
        if only or missed or unknown:
            return 1
        print(f"fbcons-readback: PASS — every one of the {len(distinct)} "
              f"distinct lines of the serial log ({nlines} lines) from "
              f"{'the line saying what went to COM1 only' if com1 >= 0 else 'the kernel' + chr(39) + 's first'} "
              f"was seen on the screen, a line printed more than once credited "
              f"by any of its copies, and every one of the {len(stable)} rows "
              f"two looks agreed on is in the log")
        return 0

    def moved_on(texts, which):
        """2, said: of the lines round a text the screen shows none that the
        wire said before it, so that the text could not be there (#1112)."""
        print(f"fbcons-readback: {which} were said before every line of the "
              f"wire that the screen shows, or it shows none: it has moved "
              f"on, or it is not the kernel's -- nothing was judged:",
              file=sys.stderr)
        for t in texts:
            print(f"  gone by | {t}", file=sys.stderr)
        return 2

    try:
        if a.all_lines:
            rc = every_line()
            return rc
        # #1112: the monitor before the wait, so that a machine to be stopped
        # is as soon as the wire has said when.
        mon_at = monitor(time.time() + a.budget) if a.freeze and \
            not a.no_uart else None
        if a.no_uart:
            if not screen_wait_for(a.wait_for, a.budget):
                err = (q.stderr.read() if q.poll() is not None else "").strip()
                print(f"fbcons-readback: never saw {a.wait_for!r} on the "
                      f"screen in {a.budget:.0f}s — with no UART the screen is "
                      f"all there is, and it never drew that"
                      + (f": {err}" if err else ""), file=sys.stderr)
                return 2
            print(f"fbcons-readback: stopped the machine on {a.wait_for!r}, "
                  f"read off its screen: no UART (--no-uart)")
        elif not wait_for(a.wait_for, a.budget):
            kept = keep_wire()
            off = NEVER_OPENED.search(pump())
            if off:
                print(f"fbcons-readback: THE SCREEN NEVER OPENED — "
                      f"{off.group(0).strip()}")
                return 1
            err = (q.stderr.read() if q.poll() is not None else "").strip()
            print(f"fbcons-readback: never saw {a.wait_for!r} on the serial "
                  f"line in {a.budget:.0f}s — that says nothing about the "
                  f"framebuffer, the boot did not get there"
                  + (f": {err}" if err else "") + f"; {kept}",
                  file=sys.stderr)
            return 2

        if mon_at is not None:
            hmp(mon_at, "stop")
            stop_if_asked()
            drain()
            mark = a.wait_for.encode()
            since = len(serial_raw) - serial_raw.find(mark) - len(mark)
            print(f"fbcons-readback: stopped the machine on {a.wait_for!r}, "
                  f"{since} bytes of the wire after it")

        if a.send is not None:
            time.sleep(1.0)
            stop_if_asked()
            pump()
            typed_at = len(serial_raw)
            os.write(fd_in, a.send.encode().decode("unicode_escape")
                     .encode("latin-1"))
            if a.then_wait_for is not None and not wait_for(
                    a.then_wait_for, min(30.0, a.budget), since=typed_at):
                print(f"fbcons-readback: typed {a.send!r} and never saw "
                      f"{a.then_wait_for!r} — the machine did not answer, "
                      f"which says nothing about the framebuffer"
                      f"; {keep_wire()}", file=sys.stderr)
                return 2

        # A moment for the last lines to be drawn as well as sent -- or, with
        # --settle, long enough for a machine whose wire went quiet to write
        # whatever it is going to write on the screen alone.
        if not a.freeze and not a.no_uart:
            time.sleep(a.settle)
            stop_if_asked()
        open(log, "w").write(pump())

        look, looks, half, strays, found, missing, sides = looks_at(mon_at)
        stop_if_asked()
        open(log, "w").write(pump())
        wire = fold(pump())
        lines, unknown, cols, rows = look[:4]
        serial, _ = drawn_from(wire, cols)
        drawn = [l for l in lines if l.strip()]

        print(f"fbcons-readback: {cols}x{rows} cells, {len(drawn)} non-blank "
              f"rows, {unknown} cells matched no glyph"
              + (f", after {looks} looks: {half} at a glyph half drawn, "
                 f"{max(looks - half - 1, 0)} too soon to say"
                 if looks > 1 else ""))
        for l in drawn[-6:]:
            print(f"  screen | {l}")

        if not drawn:
            print("fbcons-readback: THE SCREEN IS BLANK — the kernel printed "
                  f"{wire.count(chr(10))} lines to the serial line and drew "
                  f"none of them")
            return 1
        if unknown:
            print(f"fbcons-readback: {unknown} cells hold something that is "
                  f"not a glyph of this font, and so did some at each of "
                  f"{looks} looks — the blitter draws, but not what the font "
                  f"says")
            return 1

        # #1112: a text that the wire said, and no look could show, was not
        # asked.  The screen has moved on past it where it has lines from after
        # it and none from before; but the console goes on by half a screen
        # when it is full (#568), so nothing has left a screen of a few rows:
        # what is not on it is missing.
        absent = [t for t in a.expect if not found[t]]
        gone = [t for t in absent if t not in missing and
                sides.get(t) == (False, True) and 4 * len(drawn) >= rows]
        absent = [t for t in absent if t not in gone]
        if absent:
            print(f"fbcons-readback: {len(absent)} of {len(a.expect)} "
                  f"expected texts are NOT ON THE SCREEN:")
            for t in absent:
                print(f"  not on screen | {t}")
            return 1
        if gone:
            return moved_on(gone, f"{len(gone)} of {len(a.expect)} expected "
                                  f"texts")
        for t in a.expect:
            print(f"fbcons-readback: on screen as expected | {t}")

        # #920: and what the wire has and the screen must not -- a line the
        # kernel printed for its log only.  Asked of the wire first: a text
        # the wire does not have either is a run that judged nothing, 2, and
        # not a pass.
        def unsaid_of(texts):
            """Those that the wire had not said when the screen was taken."""
            return [t for t in texts if fold(t) not in
                    (look.wire if found[t] else look.said)]
        unsaid = unsaid_of(a.absent)
        if unsaid:
            print(f"fbcons-readback: {len(unsaid)} of {len(a.absent)} texts "
                  f"to be kept off the screen are not on the wire either -- "
                  f"nothing was judged:", file=sys.stderr)
            for t in unsaid:
                print(f"  not on the wire | {t}", file=sys.stderr)
            return 2
        shown = [t for t in a.absent if found[t]]
        if shown:
            print(f"fbcons-readback: {len(shown)} of {len(a.absent)} texts "
                  f"the kernel printed for its log only are ON THE SCREEN:")
            for t in shown:
                print(f"  on screen | {t}")
            return 1
        gone = [t for t in a.absent if t not in missing]
        if gone:
            return moved_on(gone, f"{len(gone)} of {len(a.absent)} texts to "
                                  f"be kept off the screen")
        for t in a.absent:
            print(f"fbcons-readback: on the wire and not on the screen, as "
                  f"asked | {t}")

        # #1103: and what one writer printed once must be on one row -- two
        # rows are two roads drawing it, none is a road that lost it.  Asked
        # of the wire first, as --absent is: a text the wire does not have
        # is a run that judged nothing.
        unsaid = unsaid_of(a.once)
        if unsaid:
            print(f"fbcons-readback: {len(unsaid)} of {len(a.once)} texts "
                  f"to be on one row are not on the wire either -- nothing "
                  f"was judged:", file=sys.stderr)
            for t in unsaid:
                print(f"  not on the wire | {t}", file=sys.stderr)
            return 2
        gone = [t for t in a.once if not found[t] and t not in missing]
        wrong = [(t, found[t]) for t in a.once
                 if found[t] != 1 and t not in gone]
        if wrong:
            print(f"fbcons-readback: {len(wrong)} of {len(a.once)} texts "
                  f"printed once are NOT ON ONE ROW of the screen:")
            for t, n in wrong:
                print(f"  on {n} rows | {t}")
            return 1
        if gone:
            return moved_on(gone, f"{len(gone)} of {len(a.once)} texts "
                                  f"printed once")
        for t in a.once:
            print(f"fbcons-readback: on the wire and on one row of the "
                  f"screen, as asked | {t}")

        if a.no_uart:
            print("fbcons-readback: PASS — read off the screen of a machine "
                  "with no UART; comparing it with a serial log is NOT "
                  "ASKED, there is none")
            return 0

        # Every row long enough to be distinctive must be somewhere in the log:
        # on one look at least, since a row is drawn over what stood there
        # (#1112).
        checked = tell(lines)
        strays = [l for l in strays if l not in serial]
        if not checked and (a.expect or a.absent or a.once):
            # #1120: 2 there threw away what was asked, and had held.
            print("fbcons-readback: PASS — the screen is as asked; comparing "
                  "it with the serial log is NOT ASKED, no row being long "
                  "enough to look for there")
            return 0
        if not checked:
            print("fbcons-readback: nothing on screen is long enough to look "
                  "for in the log — NOT ASKED, rerun somewhere the kernel "
                  "prints more")
            return 2
        if strays:
            print(f"fbcons-readback: {len(strays)} of {len(checked)} rows are "
                  f"NOT in the serial log — the screen and the wire disagree:")
            for l in strays[:5]:
                print(f"  only on screen | {l}")
            return 1

        print(f"fbcons-readback: PASS — all {len(checked)} distinctive rows "
              f"read back off the panel appear verbatim in the serial log")
        rc = 0
    # The instrument breaking, in any mode, is a run that could not be made,
    # not a screen that disagreed: a monitor closed or timed out, a
    # screendump cut short or not a PPM (#661's review, two rounds) -- and
    # the report itself, stdout written a line at a time to a reader gone or
    # a full disk (#661's review, thirteen rounds).
    except (OSError, SystemExit, ValueError) as e:
        print(f"fbcons-readback: the experiment broke: {stopped_or(e)}",
              file=sys.stderr)
        rc = 2
    finally:
        q.kill()
        q.wait()
        os.close(fd_out)
        os.close(fd_in)
        for path in (mon, fifo + ".in", fifo + ".out"):
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass
        # Two qemus on one machine manufacture each other's failures, so a
        # run whose lock was taken from it is not made, whatever it found --
        # raised, since a finally cannot change what the try already returned,
        # and every mode but plain's PASS returns from inside it (#661's
        # review, twelve rounds).
        if not give_lock_back(mine):
            raise NotOurLock(NOT_OUR_LOCK)
    return rc


if __name__ == "__main__":
    # stdout a line at a time, as stderr is: in a log that takes both, as
    # ablate.sh's do, every line where it happened -- "stopped the machine
    # on" before the line saying why the run broke after it, not after
    # (#661's review, twelve rounds).
    if sys.stdout is not None:
        sys.stdout.reconfigure(line_buffering=True)
    # An OSError past main()'s own handlers: a report that could not be
    # written -- stderr into a tee the same Ctrl-C killed, a terminal hung up
    # --, the lock that could not be made for a reason other than another
    # run's, before anything was taken, or a file of the run's in /tmp that
    # the final cleanup could not remove for a reason other than its being
    # gone, which leaves the lock behind as well; and NotOurLock, the lock
    # taken from the run, which only a raise gets past a try's return.  A run
    # not made, said where it still can be, after what stdout holds, and
    # still one whose stop, if it was asked for, is below (#661's review,
    # twelve rounds).
    try:
        rc = main()
    except (OSError, NotOurLock) as e:
        rc = 2
        say_last(f"fbcons-readback: the experiment broke: {e}")
    # A run asked to stop has given everything back by now, and dies by the
    # signal it was sent, so the shell that started it sees a signal and a
    # loop of readbacks ends at Ctrl-C (#661's review, eight rounds);
    # ablate.sh takes a status above 128 for a run not made.  Flushed by
    # hand: a pipe or terminal gone with the same signal must not turn the
    # status into Python's 120.  Asked after, since a flush into a full pipe
    # can take as long as its reader does.
    for stream in (sys.stdout, sys.stderr):
        if stream is None:		# closed when the run was started
            continue
        try:
            stream.flush()
        except OSError:
            pass
    asked = signal.sigpending() & STOP
    if asked:
        sig = min(asked)
        signal.signal(sig, signal.SIG_DFL)
        signal.pthread_sigmask(signal.SIG_UNBLOCK, {sig})
        os._exit(128 + sig)
    os._exit(rc if isinstance(rc, int) else 1)
