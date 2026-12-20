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
DEEP=${CLLTK_DEEP:-false}
STOP_ON_FAILURE=${CLLTK_STOP_ON_FAILURE:-false}

usage() {
    echo "Usage: $0 [OPTIONS]"
    echo ""
    echo "Run the kernel CI pipeline locally (user space: run_all_userspace.sh)."
    echo ""
    echo "Options:"
    echo "  --skip-static        Skip static analysis (W=1, sparse, smatch, coccinelle)"
    echo "  --skip-debug         Skip the debug kernel profile (slow without KVM)"
    echo "  --kcsan              Also run the KCSAN profile (in CI per PR; needs the"
    echo "                       self-built kernel, see build_test_kernel.sh)"
    echo "  --deep               Local deep checks on self-built kernels (built once,"
    echo "                       cached in build/kernels): full checkers with every"
    echo "                       suite repeated and a load/unload soak, fault"
    echo "                       injection, PREEMPT_RT, coverage, KCSAN, KMSAN"
    echo "                       (x86_64), the longterm kernels 6.18, 6.12, 6.6, and"
    echo "                       the other architectures (x86_64, aarch64, s390x)"
    echo "                       under emulation"
    echo "  --stop-on-failure    Stop immediately on first failure"
    echo "  --help               Show this help message"
    echo ""
    echo "Environment variables:"
    echo "  CLLTK_SKIP_KERNEL_STATIC=true   Skip static analysis"
    echo "  CLLTK_SKIP_KERNEL_DEBUG=true    Skip the debug profile"
    echo "  CLLTK_KERNEL_KCSAN=true         Run the KCSAN profile"
    echo "  CLLTK_DEEP=true                 Run the deep checks"
    echo "  CLLTK_DEEP_REPEAT=<n>           deep: boots per KUnit suite (default 3)"
    echo "  CLLTK_DEEP_CYCLES=<n>           deep: example load/unload cycles (default 200)"
    echo "  CLLTK_DEEP_FAULT_FIRST=<n>      deep: first allocation to fail (default 150)"
    echo "  CLLTK_DEEP_FAULT_POINTS=<n>     deep: fault injection boots (default 250)"
    echo "                                  (measured on 7.3/arm64: the module loader makes the"
    echo "                                  first ~190 allocations, clltk's registration up to"
    echo "                                  ~380; 1 and 400 cover everything)"
    echo "  CLLTK_STOP_ON_FAILURE=true      Stop on first failure"
    echo "  CLLTK_KTEST_*                   passed on to step_kernel_test.sh"
    exit 0
}

while [[ $# -gt 0 ]]; do
    case $1 in
        --skip-static) SKIP_STATIC=true; shift ;;
        --skip-debug) SKIP_DEBUG=true; shift ;;
        --kcsan) KCSAN=true; shift ;;
        --deep) DEEP=true; shift ;;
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
echo "  Deep checks:          $DEEP"
echo "  Stop on failure:      $STOP_ON_FAILURE"
echo ""

FAILED_STEPS=()
PASSED_STEPS=()
TIMINGS=()

# run_step <name> <script> [args...]; environment for the step: VAR=value
# words before the script name, e.g. run_step "x" CLLTK_KTEST_REPEAT=3 step.sh
run_step() {
    local name="$1"
    shift
    local env_vars=()
    while [[ "$1" == *=* ]]; do
        env_vars+=("$1")
        shift
    done
    local script="$1"
    shift

    echo ""
    echo "========================================"
    echo ">>> Running: $name"
    echo "========================================"

    local start=$SECONDS
    if env "${env_vars[@]}" "$SCRIPT_DIR/$script" "$@"; then
        echo "<<< $name: PASSED"
        PASSED_STEPS+=("$name")
        TIMINGS+=("| $name | passed | $((SECONDS - start)) |")
        return 0
    else
        echo "<<< $name: FAILED"
        FAILED_STEPS+=("$name")
        TIMINGS+=("| $name | FAILED | $((SECONDS - start)) |")
        if $STOP_ON_FAILURE; then
            echo ""
            echo "Stopping due to --stop-on-failure"
            exit 1
        fi
        return 1
    fi
}

# Pull request jobs: kernel (stock, with static analysis), kernel (debug); CI
# also runs kcsan, kmsan, the longterm kernels and coverage on prebuilt kernels
if ! $SKIP_STATIC; then
    run_step "Kernel Static Analysis" "step_kernel_static.sh" || true
fi
run_step "Kernel Tests (stock)" "step_kernel_test.sh" stock || true
if ! $SKIP_DEBUG; then
    run_step "Kernel Tests (debug)" "step_kernel_test.sh" debug || true
fi
if $KCSAN || $DEEP; then
    run_step "Kernel Tests (kcsan)" "step_kernel_test.sh" kcsan || true
fi

if $DEEP; then
    REPEAT=${CLLTK_DEEP_REPEAT:-3}
    CYCLES=${CLLTK_DEEP_CYCLES:-200}
    # every checker that runs together, each suite booted REPEAT times, a long
    # load/unload soak and the fault injection boots: by default only the
    # allocations from where the kernel's module loader is done (about 190 on
    # 7.3/arm64) to past clltk's registration (about 380), with margin
    run_step "Kernel Tests (full, ${REPEAT}x, ${CYCLES} cycles)" \
        CLLTK_KTEST_REPEAT="$REPEAT" CLLTK_KTEST_CYCLES="$CYCLES" CLLTK_KTEST_TIMEOUT=1800 \
        CLLTK_KTEST_FAULT_FIRST="${CLLTK_DEEP_FAULT_FIRST:-150}" \
        CLLTK_KTEST_FAULT_POINTS="${CLLTK_DEEP_FAULT_POINTS:-250}" \
        step_kernel_test.sh full || true
    run_step "Kernel Tests (rt)" step_kernel_test.sh rt || true
    run_step "Kernel Tests (nopreempt, 6.12.122)" CLLTK_KERNEL_VERSION=6.12.122 \
        step_kernel_test.sh nopreempt || true
    run_step "Kernel Tests (gcov)" step_kernel_test.sh gcov || true
    # KMSAN exists for x86_64 only: cross-built and emulated on other hosts
    run_step "Kernel Tests (kmsan, x86_64)" CLLTK_KTEST_ARCH=x86_64 CLLTK_KTEST_TIMEOUT=1800 \
        step_kernel_test.sh kmsan || true
    for version in 6.18.68 6.12.122 6.6.165; do
        run_step "Kernel Tests (full, $version)" CLLTK_KERNEL_VERSION="$version" \
            step_kernel_test.sh full || true
    done
    # the other architectures, emulated: x86_64 (CI's), aarch64, s390x (big
    # endian: its kernel trace files are decoded on this host)
    for arch in x86_64 aarch64 s390x; do
        [ "$arch" = "$(uname -m)" ] && continue
        run_step "Kernel Tests (plain, $arch)" CLLTK_KTEST_ARCH="$arch" CLLTK_KTEST_TIMEOUT=1800 \
            step_kernel_test.sh plain || true
    done
fi

echo ""
echo "========================================"
echo "CI Pipeline Summary (kernel)"
echo "========================================"
echo ""
echo "| step | result | seconds |"
echo "|---|---|---|"
printf '%s\n' "${TIMINGS[@]}"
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
