#!/usr/bin/env bash
# Copyright (c) 2024, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# CI Step: Run Tests
# Usage: ./scripts/ci-cd/step_test.sh
# Exit: 0 = success, 1 = tests failed

set -euo pipefail

ROOT_PATH=$(git rev-parse --show-toplevel)
cd "${ROOT_PATH}"

echo "========================================"
echo "CI Step: Tests"
echo "========================================"

BUILD_DIR="${BUILD_DIR:-./build/}"
BUILD_DIR=$(realpath "$BUILD_DIR")/

# Clear traces if path is set
if [ -n "${CLLTK_TRACING_PATH:-}" ]; then
    rm -f "${CLLTK_TRACING_PATH}"/* 2>/dev/null || true
fi

# C/C++ tests
echo "Running C/C++ tests..."
if ! ctest --test-dir "$BUILD_DIR" --output-on-failure; then
    echo "FAILED: C/C++ tests failed"
    exit 1
fi
echo "C/C++ tests: PASSED"
echo ""

# Python tests: in parallel processes when pytest-xdist is there (the CI
# image has it), one per CPU - most of their time is waiting for processes
# they start. pytest runs the unittest test cases unchanged; without
# pytest-xdist they run one at a time.
# The parallel run leaves out tests/packaging: those build the RPMs by
# reconfiguring and rebuilding the shared build directory, which breaks tests
# running beside them. step_package_validate.sh runs them (CI: package job).
echo "Running Python tests..."
if python3 -c "import xdist" 2>/dev/null; then
    PYTHON_TESTS=(python3 -m pytest -n auto -q -p no:cacheprovider -o pythonpath=tests
        --ignore=tests/packaging tests/)
else
    PYTHON_TESTS=(python3 -m unittest discover -v -s "./tests" -p 'test_*.py')
fi
if ! "${PYTHON_TESTS[@]}"; then
    echo "FAILED: Python tests failed"
    exit 1
fi
echo "Python tests: PASSED"
echo ""

echo "========================================"
echo "PASSED: All tests successful"
exit 0
