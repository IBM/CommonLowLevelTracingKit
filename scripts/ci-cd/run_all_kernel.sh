#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# CI Orchestrator: run all kernel CI steps
# Usage: ./scripts/ci-cd/run_all_kernel.sh [OPTIONS]
#
# Runs the kernel part of the CI pipeline locally, identical to what runs on
# GitHub Actions. The user space part has its own runner: run_all_userspace.sh.
# Run it inside the dev or kernel-test container image, which contain the
# kernels, QEMU and the checkers:
#   ./scripts/container.sh ./scripts/ci-cd/run_all_kernel.sh
#
# Exit: 0 = all passed, 1 = any failed

set -euo pipefail

ROOT_PATH=$(git rev-parse --show-toplevel)
cd "${ROOT_PATH}"

SKIP_STATIC=${CLLTK_SKIP_KERNEL_STATIC:-false}
SKIP_DEBUG=${CLLTK_SKIP_KERNEL_DEBUG:-false}
KCSAN=${CLLTK_KERNEL_KCSAN:-false}
STOP_ON_FAILURE=${CLLTK_STOP_ON_FAILURE:-false}

usage() {
    echo "Usage: $0 [OPTIONS]"
    echo ""
    echo "Run the kernel CI pipeline locally (user space: run_all_userspace.sh)."
    echo ""
    echo "Options:"
    echo "  --skip-static        Skip static analysis (W=1, sparse, smatch, coccinelle)"
    echo "  --skip-debug         Skip the debug kernel profile (slow without KVM)"
    echo "  --kcsan              Also run the KCSAN profile (nightly in CI; needs the"
    echo "                       self-built kernel, see build_test_kernel.sh)"
    echo "  --stop-on-failure    Stop immediately on first failure"
    echo "  --help               Show this help message"
    echo ""
    echo "Environment variables:"
    echo "  CLLTK_SKIP_KERNEL_STATIC=true   Skip static analysis"
    echo "  CLLTK_SKIP_KERNEL_DEBUG=true    Skip the debug profile"
    echo "  CLLTK_KERNEL_KCSAN=true         Run the KCSAN profile"
    echo "  CLLTK_STOP_ON_FAILURE=true      Stop on first failure"
    echo "  CLLTK_KTEST_*                   passed on to step_kernel_test.sh"
    exit 0
}

while [[ $# -gt 0 ]]; do
    case $1 in
        --skip-static) SKIP_STATIC=true; shift ;;
        --skip-debug) SKIP_DEBUG=true; shift ;;
        --kcsan) KCSAN=true; shift ;;
        --stop-on-failure) STOP_ON_FAILURE=true; shift ;;
        --help) usage ;;
        *) echo "Unknown option: $1"; usage ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "========================================"
echo "CI Pipeline - Kernel"
echo "========================================"
echo "Options:"
echo "  Skip static analysis: $SKIP_STATIC"
echo "  Skip debug profile:   $SKIP_DEBUG"
echo "  KCSAN profile:        $KCSAN"
echo "  Stop on failure:      $STOP_ON_FAILURE"
echo ""

FAILED_STEPS=()
PASSED_STEPS=()

run_step() {
    local name="$1"
    local script="$2"
    shift 2

    echo ""
    echo "========================================"
    echo ">>> Running: $name"
    echo "========================================"

    if "$SCRIPT_DIR/$script" "$@"; then
        echo "<<< $name: PASSED"
        PASSED_STEPS+=("$name")
        return 0
    else
        echo "<<< $name: FAILED"
        FAILED_STEPS+=("$name")
        if $STOP_ON_FAILURE; then
            echo ""
            echo "Stopping due to --stop-on-failure"
            exit 1
        fi
        return 1
    fi
}

# Same jobs as CI: kernel-static, kernel (stock), kernel (debug); kcsan nightly
if ! $SKIP_STATIC; then
    run_step "Kernel Static Analysis" "step_kernel_static.sh" || true
fi
run_step "Kernel Tests (stock)" "step_kernel_test.sh" stock || true
if ! $SKIP_DEBUG; then
    run_step "Kernel Tests (debug)" "step_kernel_test.sh" debug || true
fi
if $KCSAN; then
    run_step "Kernel Tests (kcsan)" "step_kernel_test.sh" kcsan || true
fi

echo ""
echo "========================================"
echo "CI Pipeline Summary (kernel)"
echo "========================================"
echo ""

if [ ${#PASSED_STEPS[@]} -gt 0 ]; then
    echo "PASSED steps:"
    for step in "${PASSED_STEPS[@]}"; do
        echo "  - $step"
    done
fi

if [ ${#FAILED_STEPS[@]} -gt 0 ]; then
    echo ""
    echo "FAILED steps:"
    for step in "${FAILED_STEPS[@]}"; do
        echo "  - $step"
    done
    echo ""
    echo "========================================"
    echo "CI Pipeline (kernel): FAILED"
    echo "========================================"
    exit 1
fi
echo ""
echo "========================================"
echo "CI Pipeline (kernel): PASSED"
echo "========================================"
exit 0
