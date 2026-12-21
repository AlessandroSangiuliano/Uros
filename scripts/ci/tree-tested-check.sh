#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# ci/tree-tested-check.sh -- ci/tree-tested.sh asked over commits made for it,
# in a repository of its own (#1068).
#
# The push campaign runs nothing for a commit tree-tested.sh calls tested, so
# a wrong "tested" is a tree that no runner boots until the nightly.  Each case
# is a commit whose message says what union-report.py's sentences say, or says
# it wrong, and the answer it must get:
#   named        the union's tree is this commit's, and the merge test of that
#                union names its run: tested, exit 0
#   lengths      the same, the merge test naming the union's commit by more
#                characters than the union's sentence: tested, exit 0
#   another tree the union's tree is not this commit's: not tested, exit 1
#   no tree      the message names no union: not tested, exit 1
#   no run       the union's tree is this commit's, and no merge test is named
#                -- a union of tests or scripts only: not tested, exit 1
#   another union the merge test named is of another commit: not tested, exit 1
#
# Usage:  scripts/ci/tree-tested-check.sh
# Any argument is ignored: --kvm and --tcg, which ablate.sh gives a Script: as
# its arm's accelerator, say nothing to a check that boots nothing (#1118).
# Each case's line ends PASS or WRONG.  Exit status: 0 every case PASS ·
# 1 a case WRONG · 2 the repository could not be made.

set -u

REPO=$(cd "$(dirname "$0")/../.." && pwd)
TT=$REPO/scripts/ci/tree-tested.sh
W=$(mktemp -d "${TMPDIR:-/tmp}/tree-tested-check.XXXXXX") || exit 2
trap 'rm -rf "$W"' EXIT
pass=0 wrong=0

git -C "$W" init -q 2>/dev/null || { echo "tree-tested-check: git init failed" >&2; exit 2; }
export GIT_AUTHOR_NAME=check GIT_AUTHOR_EMAIL=check@invalid GIT_COMMITTER_NAME=check GIT_COMMITTER_EMAIL=check@invalid
echo one > "$W/f"
git -C "$W" add f && git -C "$W" commit -q -m base || exit 2
tree=$(git -C "$W" rev-parse HEAD^{tree})
other=$(printf 'two\n' | git -C "$W" hash-object -w --stdin)
other_tree=$(printf '100644 blob %s\tf\n' "$other" | git -C "$W" mktree)
union=1234abcd5678ef90aa11bb22cc33dd44ee55ff66

# CASE WANT MESSAGE: a commit of the base's tree with MESSAGE, asked.
ask() {
	local name=$1 want=$2 msg=$3 c out rc
	c=$(git -C "$W" commit-tree "$tree" -p HEAD -m "$msg") || exit 2
	out=$(cd "$W" && bash "$TT" "$c")
	rc=$?
	if [ "$rc" = "$want" ]; then
		echo "tree-tested-check: $name: exit $rc, as it must: $out -- PASS"
		pass=$((pass + 1))
	else
		echo "tree-tested-check: $name: exit $rc where it must be $want: $out -- WRONG"
		wrong=$((wrong + 1))
	fi
}

t8=$(printf '%.8s' "$tree")
o8=$(printf '%.8s' "$other_tree")
u8=$(printf '%.8s' "$union")
u12=$(printf '%.12s' "$union")
said="Merge feature/1-x: what it does -- why.  In the union prova-unione-1-2 at $u8, tree"
mt="Merge test at $u8 on GitHub's runners, run 4242, 16 jobs at -smp 4 and 1"

ask "named" 0 "$said $t8, over 0badc0de, with #2: ...; all 9 ablations applying.  $mt (#1)"
ask "lengths" 0 "$said $t8, over 0badc0de, with #2: ...  Merge test at $u12 on GitHub's runners, run 4242 (#1)"
ask "another tree" 1 "$said $o8, over 0badc0de, with #2: ...  $mt (#1)"
ask "no tree" 1 "Merge feature/1-x: what it does -- why.  The union's giro and merge test are said in the merge of feature/2-y (#1)"
ask "no run" 1 "$said $t8, over 0badc0de, with #2: ...; all 9 ablations applying (#1)"
ask "another union" 1 "$said $t8, over 0badc0de, with #2: ...  Merge test at 9999eeee on GitHub's runners, run 4242 (#1)"

echo "tree-tested-check: $pass PASS, $wrong WRONG"
[ "$wrong" = 0 ]
