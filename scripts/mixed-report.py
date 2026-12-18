#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# mixed-report.py -- whether a report a run waited for is in its log all the
# same, its bytes in order among another writer's (#1012).
#
# On i386 two writers share COM1 with no lock in common: the kernel's console,
# where a test's printf goes, and char_server's uart.so, which sends ush's
# banner to the 16550 itself (#287, #544).  Their bytes can interleave one by
# one.  On 26/11 xfile_write's "NOT ASKED" came out spread over 170 bytes,
# ush's banner between its letters, and suite-i386.sh said the test had never
# reported: a reader went after xfile_test.
#
# The suite waits for a report by a basic regular expression.  This reads from
# it what every match must hold -- its literal characters, in order, for each
# alternative -- and looks for them in the raw log as a subsequence, in the
# shortest stretch that holds them, no longer than BOUND times their count.
# It says where the stretch is, how long, and the bytes in it that are not the
# report's; or nothing.
#
# The bound.  A mix interleaves two lines a byte or a few at a time, so the
# report's letters sit in a stretch not much longer than they are: in the four
# reds of OMEGA's 794 runs where a report came mixed with ush's banner, 22
# letters in 31, 40 and 42 bytes and 31 letters in 63, 1.41 to 2.03 times
# their count.  The bound is two and a half times the letters.  By chance: over
# the fifteen healthy logs of the giro of c6f26d1d, each of the 41 reports
# suite-i386.sh waits for taken out in turn and masked as its mixed_reports()
# masks them, 615 questions, it found nothing; at three times, one --
# hello_server's exec tests, 37 letters in 101 bytes, 2.73 times -- and at four
# times, 18.
#
# A line that matches another report the run waits for is not a place for
# this one's letters: given with --mask, such lines are blanked as clean()'s
# are, and so are the lines that start a report.  Without it, over the healthy logs of a giro with a report taken out,
# the letters of one of bootstrap's long notification lines were found 50
# times in 585, put together from its neighbours, which say nearly the same
# words.
#
# suite-i386.sh asks it of each report that started and was not seen, in
# mixed_reports(), and says its line beside "never reported".
#
# Usage:  mixed-report.py LOG PATTERN [--bound N] [--mask PATTERN]...
# Exit:   0 found, its line printed · 1 not found · 2 a file it cannot read
import re
import sys

BOUND_DEFAULT = 2.5


def skeletons(bre):
    """The literal characters every match of BRE must hold, in order, one
    string per alternative.  Handles what suite-i386.sh's patterns use:
    \\( \\| \\) (one level), [...] with or without *, '.', '\\X', 'c*'."""
    def split_top(s):
        parts, depth, cur, i = [], 0, "", 0
        while i < len(s):
            if s.startswith("\\(", i):
                depth += 1; cur += s[i:i + 2]; i += 2
            elif s.startswith("\\)", i):
                depth -= 1; cur += s[i:i + 2]; i += 2
            elif s.startswith("\\|", i) and depth == 0:
                parts.append(cur); cur = ""; i += 2
            else:
                cur += s[i]; i += 1
        parts.append(cur)
        return parts

    def expand(s):
        a = s.find("\\(")
        if a < 0:
            return [s]
        depth, i = 0, a
        while i < len(s):
            if s.startswith("\\(", i):
                depth += 1; i += 2; continue
            if s.startswith("\\)", i):
                depth -= 1
                if depth == 0:
                    break
                i += 2; continue
            i += 1
        inner, rest = s[a + 2:i], s[i + 2:]
        out = []
        for alt in split_top(inner):
            for tail in expand(rest):
                out.append(s[:a] + alt + tail)
        return out

    def literal(s):
        out, i = [], 0
        while i < len(s):
            c = s[i]
            if c == "[":
                j = s.find("]", i + 2)
                i = (j if j >= 0 else len(s) - 1) + 1
                if i < len(s) and s[i] == "*":
                    i += 1
                continue
            if c == "\\" and i + 1 < len(s):
                ch, i = s[i + 1], i + 2
            elif c == ".":
                ch, i = None, i + 1
            else:
                ch, i = c, i + 1
            if i < len(s) and s[i] == "*":
                i += 1
                continue
            if ch is not None:
                out.append(ch)
        return "".join(out)

    return [literal(e) for alt in split_top(bre) for e in expand(alt)]


def bre_to_python(bre):
    """A basic regular expression as suite-i386.sh writes them, in Python's
    syntax: \\( \\| \\) group and alternate, ( | ) + ? { } are characters."""
    out, i = [], 0
    while i < len(bre):
        c = bre[i]
        if c == "\\" and i + 1 < len(bre):
            n = bre[i + 1]
            out.append(n if n in "()|" else "\\" + n)
            i += 2
            continue
        if c == "[":
            j = bre.find("]", i + 2)
            j = j if j >= 0 else len(bre) - 1
            out.append(bre[i:j + 1])
            i = j + 1
            continue
        out.append("\\" + c if c in "()|+?{}" else c)
        i += 1
    return "".join(out)


def blank_matching(data, patterns):
    """DATA with every line one of PATTERNS matches blanked, byte for byte."""
    regs = [re.compile(bre_to_python(p)) for p in patterns]
    out = []
    for line in data.split("\n"):
        out.append("\0" * len(line) if any(r.search(line) for r in regs) else line)
    return "\n".join(out)


def shortest(data, skel, bound):
    """The shortest stretch of DATA holding SKEL's bytes in order, no longer
    than BOUND times SKEL's length: (start, end, matched positions) or None."""
    best, lim = None, bound * len(skel)
    first = skel[0]
    start = data.find(first)
    while start != -1:
        k, j, hits = 0, start, []
        while j < len(data) and j - start < lim and k < len(skel):
            if data[j] == skel[k]:
                hits.append(j)
                k += 1
            j += 1
        if k == len(skel) and (best is None or j - start < best[1] - best[0]):
            best = (start, j, hits)
        start = data.find(first, start + 1)
    return best


def masked(data):
    """DATA with what suite-i386.sh's clean() drops blanked, byte for byte, so
    that offsets stay the log's: the run conditions block, and every line
    gpu_server echoes from the console (text_puts), whose copy of a report is
    the console's text and not the report.  On 16/10 the one whole copy of
    pthread_test's "ALL 32 TESTS PASSED" in a red log was gpu_server's echo;
    the report itself was in pieces among ush's banner and another echo."""
    out, pos, inside = [], 0, False
    for line in data.split("\n"):
        drop = inside or "gpu_server: text_puts" in line
        if line.rstrip("\r") == "=== run conditions (#516) ===":
            inside = drop = True
        elif line.rstrip("\r") == "=== end run conditions ===":
            inside, drop = False, True
        out.append("\0" * len(line) if drop else line)
        pos += len(line) + 1
    return "\n".join(out)


def main(argv):
    args, bound, masks = argv[1:], BOUND_DEFAULT, []
    while len(args) > 2 and args[-2] in ("--bound", "--mask"):
        if args[-2] == "--bound":
            bound = float(args[-1])
        else:
            masks.append(args[-1])
        args = args[:-2]
    if len(args) != 2:
        print("usage: mixed-report.py LOG PATTERN [--bound N] [--mask PATTERN]...", file=sys.stderr)
        return 2
    try:
        data = masked(open(args[0], "rb").read().decode("latin-1"))
    except OSError as e:
        print("mixed-report: %s" % e, file=sys.stderr)
        return 2
    if masks:
        data = blank_matching(data, masks)
    argv = [argv[0], args[0], args[1]]
    found = None
    for skel in skeletons(argv[2]):
        skel_l = skel.encode("utf-8").decode("latin-1")
        if not skel_l:
            continue
        hit = shortest(data, skel_l, bound)
        if hit and (found is None or hit[1] - hit[0] < found[1][1] - found[1][0]):
            found = (skel_l, hit)
    if found is None:
        return 1
    skel, (a, b, hits) = found
    used = set(hits)
    other = "".join(data[i] for i in range(a, b) if i not in used)
    shown = other.encode("latin-1").decode("utf-8", "replace").replace("\r", "\\r").replace("\n", "\\n")
    print("its %d letters are in the log in order, at byte %d, within %d bytes: "
          "mixed with another writer's; the stretch's other bytes are \"%s\" (#1012)"
          % (len(skel), a, b - a, shown))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
