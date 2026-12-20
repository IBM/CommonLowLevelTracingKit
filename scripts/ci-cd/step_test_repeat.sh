#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# Local deep test step (not in CI): run the C/C++ tests repeatedly, each round
# in a new random order, to find flaky tests and order dependencies.
# Usage: ./scripts/ci-cd/step_test_repeat.sh [rounds]   (default 20)
#
# Needs a build (step_build.sh). Runs the tests one at a time: they share trace
# files, so running them in parallel is not supported (yet).
#
# Exit: 0 = every round passed, 1 = a round failed

set -euo pipefail

ROOT_PATH=$(git rev-parse --show-toplevel)
cd "${ROOT_PATH}"

ROUNDS="${1:-20}"
BUILD_DIR="${BUILD_DIR:-./build/}"
BUILD_DIR=$(realpath "$BUILD_DIR")/

echo "========================================"
echo "Deep Step: Test Repeat ($ROUNDS rounds, random order)"
echo "========================================"

for ((round = 1; round <= ROUNDS; round++)); do
    if [ -n "${CLLTK_TRACING_PATH:-}" ]; then
        rm -f "${CLLTK_TRACING_PATH}"/* 2>/dev/null || true
    fi
    if ! ctest --test-dir "$BUILD_DIR" --schedule-random --output-on-failure >"$BUILD_DIR/test_repeat.log" 2>&1; then
        grep -E "Failed|\*\*\*" "$BUILD_DIR/test_repeat.log" | head -20
        echo "FAILED: round $round of $ROUNDS (log: $BUILD_DIR/test_repeat.log)"
        exit 1
    fi
    echo "round $round/$ROUNDS: passed"
done

echo "PASSED: $ROUNDS rounds in random order"
exit 0
