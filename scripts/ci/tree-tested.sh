#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# ci/tree-tested.sh -- whether a commit's tree is the one its message says a
# merge test booted (#1068).
#
# A union is merged into the epic branch by branch, and the last merge's
# message carries the union's two sentences, which scripts/union-report.py
# writes from the rows (#1056): "In the union NAME at C, tree T, over B, ..."
# and "Merge test at C on GitHub's runners, run R, ...".  The merges are made
# so that the epic's tree is the union's -- a merge whose tree is another is
# not pushed -- so the campaign a push of the epic starts boots again the tree
# the merge test booted.  On 03/12 the campaign of 807ed0ac held six runners
# for four hours while two jobs of the next union's merge test waited behind
# it.  The nightly boots the epic every night all the same (#961).
#
# So this answers whether COMMIT is such a merge: its message names a union's
# tree, that tree is COMMIT's own -- the name being a prefix of the full hash
# -- and a merge test of that same union commit, with its run.  A union merged
# without a merge test (a change of tests or scripts only) names no run, and
# its tree was never booted on GitHub's runners: the push campaign is its
# merge test, and it runs.  Anything this cannot read is "not tested".
#
# Usage:  scripts/ci/tree-tested.sh [COMMIT]     (default HEAD)
# Prints one line, which campaign.yml puts in the run's summary.
# Exit status: 0 the tree is the one the message names, merge-tested by the
# run it names · 1 it is not, or the message does not say so · 2 COMMIT
# cannot be read.

set -u

c=${1:-HEAD}
tree=$(git rev-parse -q --verify "$c^{tree}" 2>/dev/null) ||
	{ echo "tree-tested: no commit $c"; exit 2; }
msg=$(git log -1 --format=%B "$c" 2>/dev/null) ||
	{ echo "tree-tested: no message for $c"; exit 2; }

union=$(printf '%s\n' "$msg" |
	grep -oE 'In the union [^ ]+ at [0-9a-f]{7,40}, tree [0-9a-f]{7,40}, over [0-9a-f]{7,40}' | head -1)
if [ -z "$union" ]; then
	echo "tree-tested: not tested -- the message of $(git rev-parse --short=8 "$c") names no union's tree"
	exit 1
fi
u_commit=$(printf '%s\n' "$union" | sed -E 's/.* at ([0-9a-f]+), tree .*/\1/')
u_tree=$(printf '%s\n' "$union" | sed -E 's/.*, tree ([0-9a-f]+), over .*/\1/')

case "$tree" in
"$u_tree"*) ;;
*)	echo "tree-tested: not tested -- the message names the union's tree $u_tree, and this tree is $(printf '%.8s' "$tree")"
	exit 1 ;;
esac

mt=$(printf '%s\n' "$msg" |
	grep -oE "Merge test at [0-9a-f]{7,40} on GitHub's runners, run [0-9]+" | head -1)
if [ -z "$mt" ]; then
	echo "tree-tested: not tested -- the union at $u_commit, tree $u_tree, names no merge test on GitHub's runners"
	exit 1
fi
m_commit=$(printf '%s\n' "$mt" | sed -E 's/^Merge test at ([0-9a-f]+) .*/\1/')
m_run=$(printf '%s\n' "$mt" | sed -E 's/.*, run ([0-9]+)$/\1/')
# The two names are abbreviations, perhaps of different lengths: the same
# commit when one is a prefix of the other.
case "$m_commit" in
"$u_commit"*) same=1 ;;
*)	case "$u_commit" in "$m_commit"*) same=1 ;; *) same=0 ;; esac ;;
esac
if [ "$same" = 0 ]; then
	echo "tree-tested: not tested -- the merge test named was of $m_commit, and the union is $u_commit"
	exit 1
fi

echo "tree-tested: tree $u_tree, the union at $u_commit, merge-tested by run $m_run"
exit 0
