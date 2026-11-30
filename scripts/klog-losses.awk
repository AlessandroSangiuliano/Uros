#!/usr/bin/awk -f
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# klog-losses.awk -- where the kernel's log lost bytes on the way to the wire (#1018).
#
# char_server's klog forwarder says, where each gap is, how many bytes of the
# kernel's log never reached the tty (#762): overwritten in the ring before it
# read them, or in writes the tty refused.  What those bytes held was never
# read.  A line that never arrived may have been among them, and a boot that
# lost any was not seen whole.  This prints each such line with its number in
# the log, "N: char_server: the kernel's log is missing ...", and nothing for
# a log that lost nothing.
#
# Two are left out: the ones ablations/762-widen-klog-loss.patch makes on
# purpose.  It floods the ring before the forwarder's first read and refuses
# the first write after the flood, and run-x86_64.sh's two #762 pairs ask for
# the lines saying so.  Only that widen prints "klog flood: done" and "klog:
# the first write after the flood is refused on purpose"; in a log that has
# them, the first overrun said and the first refusal said are theirs.  The
# overrun's line comes before the flood's last line, where the gap is, so the
# lines are kept until the whole log has been read.  The bytes the flood
# overwrote are its own: nothing has read the ring before it.
#
# Read the log as the console wrote it, not rejoined, so that the numbers are
# those of the log a verdict names.  The patterns are not anchored: another
# writer's half line can come before a loss line on the wire (#802).

/char_server: the kernel.s log is missing [0-9]+ bytes here -- the ring overran/ {
	n++; at[n] = FNR; kind[n] = "overrun"; text[n] = $0
	next
}
/char_server: the kernel.s log is missing up to [0-9]+ bytes here -- the tty refused/ {
	n++; at[n] = FNR; kind[n] = "refused"; text[n] = $0
	next
}
# A loss said in a shape neither of the two above has is a loss all the same.
/char_server: the kernel.s log is missing / {
	n++; at[n] = FNR; kind[n] = "other"; text[n] = $0
	next
}
/klog flood: done/ { flood = 1 }
/klog: the first write after the flood is refused on purpose/ { refusal = 1 }

END {
	for (i = 1; i <= n; i++) {
		if (kind[i] == "overrun" && flood && !flood_taken) {
			flood_taken = 1
			continue
		}
		if (kind[i] == "refused" && refusal && !refusal_taken) {
			refusal_taken = 1
			continue
		}
		sub(/\r$/, "", text[i])
		print at[i] ": " text[i]
	}
}
