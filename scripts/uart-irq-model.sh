#!/bin/bash
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# uart-irq-model.sh -- runs uart_irq_model, both ABIs, from a build (#1034).
#
# The model is a host test (src/tests/uart_irq_model): uart.so's interrupt
# handler against a model of the 16550.  This is how ablate.sh asks it: a
# Script: line runs this from the arm's tree with the arm's build in
# UROS_BUILD_DIR, and its Expect: reads what the model printed.  --kvm and
# --tcg, which ablate.sh passes under KVM and under TCG (#1118), say nothing to
# a test that boots nothing.
#
# Exit status: 0 both ABIs passed · 1 a model said WRONG · 2 no model in the
# build.
set -u
B=${UROS_BUILD_DIR:-$(cd "$(dirname "$0")/.." && pwd)/uros/build-x86_64}
rc=0
for abi in 32 64; do
	m=$B/tools/uart_irq_model_m$abi
	if [ ! -x "$m" ]; then
		echo "uart-irq-model: no $m -- the build has no uart_irq_model" >&2
		exit 2
	fi
	echo "uart-irq-model: -m$abi"
	"$m" || rc=1
done
exit $rc
