#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# char-modules-alone.sh -- each of char_server's targets built alone, in a build
# directory that has built nothing (#1014).
#
# A target that includes a header another target makes, and is not ordered
# after it, compiles in a full build, where the maker happens to run first, and
# fails when it is asked for alone.  On 30/11 ps2.so failed at device_master.h
# and uart.so at machine/pthread_impl.h, built alone, in the x86-64 char build
# and in the i386 build alike, while every full build passed.  No full build
# can see it, so this asks each target alone: a build directory of its own,
# configured from the architecture's preset with char_server on, the target
# and nothing else, and the directory removed after it.
#
# Usage:  char-modules-alone.sh [--arch x86_64|i386]
# Exit:   0 every target built alone · 1 one did not · 2 it could not be asked
#         (a configure that failed, which says nothing about the order)
#
# The build directories are uros/build-alone-TARGET in this tree, as a build
# is: nothing goes to /tmp.

set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
ARCH=x86_64
# #1118: ablate.sh tells a Script: its arm's accelerator, --kvm or --tcg, which
# says nothing to a build that boots nothing.
case ${1:-} in --kvm|--tcg) shift ;; esac
case ${1:-} in
--arch)	ARCH=${2:?--arch takes x86_64 or i386} ;;
"")	;;
*)	echo "usage: $0 [--arch x86_64|i386]" >&2; exit 2 ;;
esac
case $ARCH in
x86_64|i386) ;;
*)	echo "char-modules-alone: --arch is x86_64 or i386, not '$ARCH'" >&2; exit 2 ;;
esac

TARGETS="char_ps2_module char_ps2_mouse_module char_uart_module char_console_module char_server"
built=0 asked=0 wrong=0
for t in $TARGETS; do
	b="$REPO/uros/build-alone-$t"
	rm -rf "$b"
	if ! cmake -G Ninja -C "$REPO/uros/cmake/presets/$ARCH.cmake" -DOSFMK_BUILD_CHAR_SERVER=ON \
		-S "$REPO/uros" -B "$b" > "$b.configure.log" 2>&1; then
		echo "char-modules-alone: $t could not be asked: the configure failed ($b.configure.log)"
		rm -rf "$b"
		exit 2
	fi
	rm -f "$b.configure.log"
	asked=$((asked + 1))
	if ninja -C "$b" "$t" > "$b.log" 2>&1; then
		steps=$(grep -o '^\[[0-9]*/[0-9]*\]' "$b.log" | tail -n 1)
		echo "char-modules-alone: $t built alone, $steps steps from nothing"
		built=$((built + 1))
		rm -f "$b.log"
	else
		why=$(grep -m1 -o 'fatal error: .*' "$b.log")
		echo "char-modules-alone: $t did NOT build alone: ${why:-see $b.log} -- WRONG (#1014)"
		wrong=$((wrong + 1))
	fi
	rm -rf "$b"
done
echo "char-modules-alone: $built of $asked built alone ($ARCH)"
[ $wrong = 0 ]
