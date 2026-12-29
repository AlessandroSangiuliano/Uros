#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# generated-headers-check.py -- every object that includes a header which the
# build makes waits for it to be made (#1142).
#
# One that does not compiles or fails as ninja goes: on a tree already built the
# header is there, and in a build from scratch it is there if its maker happened
# to run first.  libdriver and 23 files of chora's modules were like that, and one
# clean build in some hundreds stopped at machine/pthread_impl.h; #1014 and #434
# had been the same thing, each found by a build that failed.
#
# Asked of a finished build, of ninja itself: what each object did include, out of
# the compiler's own list (ninja -t deps), and what it waits for, out of
# build.ninja, order-only dependencies among them.  Nothing is built.
#
# Usage: scripts/generated-headers-check.py [--kvm | --tcg] [BUILD]
#   BUILD   a finished build (default $UROS_BUILD_DIR, or uros/build-x86_64)
#   --kvm, --tcg  what ablate.sh tells every Script: it runs; nothing is booted
#           here, and either says the same (#1118)
# Exit status: 0 every one waits; 1 one does not, WRONG, each named; 2 no build to
# ask, or one that kept no list of what was included.
import collections
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def words(text):
    """The paths of a build line, its | and || left out."""
    return [w.replace("$ ", " ").replace("$:", ":")
            for w in re.split(r"(?<!\$) +", text.strip()) if w and w not in ("|", "||")]


def main():
    args = [a for a in sys.argv[1:] if a not in ("--kvm", "--tcg")]
    build = os.path.abspath(args[0] if args else
                            os.environ.get("UROS_BUILD_DIR") or HERE + "/uros/build-x86_64")
    try:
        with open(build + "/build.ninja", encoding="utf-8") as f:
            text = f.read().replace("$\n", "")
    except OSError as e:
        print(f"generated-headers: no build to ask: {e}")
        return 2

    needs, made = collections.defaultdict(set), {}
    for m in re.finditer(r"^build (.*?)(?<!\$): \S+ ?(.*)$", text, re.M):
        outs = words(m.group(1))
        for out in outs:
            needs[out].update(words(m.group(2)))
            made[os.path.normpath(os.path.join(build, out))] = out
        for out in outs[1:]:
            needs[out].add(outs[0])

    after = {}

    def waits_for(target):
        """All that is made before `target', however far."""
        if target not in after:
            seen, todo = set(), [target]
            while todo:
                for n in needs.get(todo.pop(), ()):
                    if n not in seen:
                        seen.add(n)
                        todo.append(n)
            after[target] = seen
        return after[target]

    deps = subprocess.run(["ninja", "-C", build, "-t", "deps"], capture_output=True, text=True).stdout
    objects, target, late = 0, None, collections.defaultdict(list)
    for line in deps.splitlines():
        if line and not line.startswith(" "):
            target = line.split(": ")[0]
            # What a build of before included says nothing of this one.
            if target not in needs or "(STALE)" in line:
                target = None
            else:
                objects += 1
        elif target and line.strip():
            header = made.get(os.path.normpath(os.path.join(build, line.strip())))
            if header and header != target and header not in waits_for(target):
                late[header].append(target)
    if objects == 0:
        print(f"generated-headers: {build} kept no list of what its objects included: is it built?")
        return 2
    for header in sorted(late):
        print(f"generated-headers: {header} is included by {len(late[header])} object(s) that do not wait for it -- WRONG (#1142):")
        for o in sorted(late[header]):
            print(f"    {o}")
    if not late:
        print(f"generated-headers: each of {objects} objects waits for the headers it includes that the build makes (#1142)")
    return 1 if late else 0


if __name__ == "__main__":
    sys.exit(main())
