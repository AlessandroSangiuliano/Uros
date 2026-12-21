#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# ps2-mouse-model.sh -- runs ps2_mouse_model, both ABIs, from a build (#1042).
#
# The model is a host test (src/tests/ps2_mouse_model): ps2_mouse.so against
# a model of the 8042 and of a mouse.  This is how ablate.sh asks it, as it
# asks uart_irq_model through scripts/uart-irq-model.sh: a Script: line runs
# this from the arm's tree with the arm's build in UROS_BUILD_DIR, and its
# Expect: reads what the model printed.  --kvm and --tcg, which ablate.sh
# passes under KVM and under TCG (#1118), say nothing to a test that boots
# nothing.
#
# Exit status: 0 both ABIs passed · 1 a model said WRONG · 2 no model in the
# build.
set -u
B=${UROS_BUILD_DIR:-$(cd "$(dirname "$0")/.." && pwd)/uros/build-x86_64}
rc=0
for abi in 32 64; do
	m=$B/tools/ps2_mouse_model_m$abi
	if [ ! -x "$m" ]; then
		echo "ps2-mouse-model: no $m -- the build has no ps2_mouse_model" >&2
		exit 2
	fi
	echo "ps2-mouse-model: -m$abi"
	"$m" || rc=1
done
exit $rc
