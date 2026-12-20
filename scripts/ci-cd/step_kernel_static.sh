#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# CI Step: static analysis of the kernel modules, against the kernel build tree
# (no kernel build, no boot).
#
#   W=1         extra compiler warnings
#   sparse      address spaces (__user, __rcu), NULL vs 0, endianness, ...
#   smatch      kernel-aware checks: sleeping in atomic context, locking,
#               off-by-one, unchecked errors, ...
#   coccinelle  the kernel's semantic patches (make coccicheck): API misuse,
#               use after free, ...
#
# Checks the clltk module (with its KUnit suites), the KUnit test module and
# the example module, because the public kernel header is compiled into every
# module that uses clltk.
#
# Distro sparse and smatch are too old for current kernel headers, and kbuild
# then SILENTLY skips them; the kernel-test container image builds both from
# pinned commits. This step fails if a checker is not usable instead of passing
# without having checked anything.
#
# Environment: CLLTK_SPARSE, CLLTK_SMATCH (default: sparse, smatch in PATH)
# Exit: 0 = no findings, 1 = findings or a checker is not usable

set -euo pipefail
ROOT_PATH=$(git rev-parse --show-toplevel)
cd "${ROOT_PATH}"

echo "========================================"
echo "CI Step: Kernel Static Analysis"
echo "========================================"

SPARSE="${CLLTK_SPARSE:-sparse}"
SMATCH="${CLLTK_SMATCH:-smatch}"

KSRC=""
for d in $(ls -d /usr/src/kernels/* 2>/dev/null | sort -V -r); do
    [[ "$d" == *+* ]] && continue
    KSRC=$d
    break
done
[ -n "$KSRC" ] || {
    echo "no kernel build tree in /usr/src/kernels (install kernel-devel)" >&2
    exit 1
}
echo "kernel tree: $KSRC"

OUT="$(realpath -m "${CLLTK_KSTATIC_OUT:-build/kernel_static}")"
rm -rf "$OUT"
mkdir -p "$OUT"

# kbuild drops a checker it considers unusable with only a warning: check first
case "$(uname -m)" in
x86_64) SRCARCH=x86 ;;
aarch64) SRCARCH=arm64 ;;
*)
    echo "unsupported arch $(uname -m)" >&2
    exit 1
    ;;
esac
for checker in "$SPARSE" "$SMATCH -p=kernel"; do
    # shellcheck disable=SC2086
    if [ "$("$KSRC/scripts/checker-valid.sh" $checker --arch=$SRCARCH -mlittle-endian -m64)" != 1 ]; then
        echo "FAIL: checker \"$checker\" is missing or too old for $KSRC" >&2
        exit 1
    fi
    echo "checker ok: $checker ($(${checker%% *} --version 2>&1 | head -1))"
done
command -v spatch >/dev/null || {
    echo "FAIL: coccinelle (spatch) is missing" >&2
    exit 1
}

MODULE_DIR="$ROOT_PATH/kernel_tracing_library/src"
SYMVERS="$MODULE_DIR/Module.symvers"
DIRS=("$MODULE_DIR" "$ROOT_PATH/kernel_tracing_library/tests/kunit"
    "$ROOT_PATH/examples/simple_kernel_module")
# coccicheck M=<dir> checks the files inside <dir> only, not the objects a
# module builds from elsewhere: the shared core and the internal tests that
# the clltk module compiles are checked as directories of their own
COCCI_DIRS=("${DIRS[@]}" "$ROOT_PATH/kernel_tracing_library/tests/internal"
    "$ROOT_PATH/tracing_library/source")

# make_module <dir> <target> <extra make args...>: clean, then make target
make_module() {
    local dir=$1 target=$2
    shift 2
    local extra=(KBUILD_EXTRA_SYMBOLS="$SYMVERS")
    [ "$dir" = "$MODULE_DIR" ] && extra=(CLLTK_KUNIT=1)
    make -s -C "$KSRC" M="$dir" clean >/dev/null 2>&1 || true
    make -C "$KSRC" M="$dir" "${extra[@]}" "$@" "$target" 2>&1
}

# the other modules link against the symbols of the clltk module
(cd "$MODULE_DIR" && make -s KERNEL_SRC="$KSRC" CLLTK_KUNIT=1 modules) >"$OUT/build.log" 2>&1 || {
    tail -20 "$OUT/build.log"
    echo "FAIL: module build failed"
    exit 1
}
cp "$SYMVERS" "$OUT/Module.symvers"

FINDINGS=0
# run_check <name> <make target> <finding regex> <make args...>
run_check() {
    local name=$1 target=$2 pattern=$3
    shift 3
    local dirs=("${DIRS[@]}")
    [ "$name" = coccinelle ] && dirs=("${COCCI_DIRS[@]}")
    for dir in "${dirs[@]}"; do
        local log
        log="$OUT/$name-$(basename "$dir").log"
        local rc=0
        make_module "$dir" "$target" "$@" >"$log" || rc=$?
        # the clltk module was cleaned: restore its symbols for the others
        cp "$OUT/Module.symvers" "$SYMVERS"
        local found
        found=$(grep -E "$pattern" "$log" | grep -v "pahole version" | sort -u || true)
        if [ "$rc" -ne 0 ]; then
            # a checker that crashed or a build that broke has not checked
            # anything, whatever its log matches
            echo "FAIL: $name in $(basename "$dir"): make exited with $rc (log: $log)"
            tail -5 "$log" | sed 's/^/    /'
            FINDINGS=1
        elif [ -n "$found" ]; then
            echo "FAIL: $name in $(basename "$dir"):"
            echo "$found" | sed 's/^/    /'
            FINDINGS=1
        else
            echo "ok:   $name in $(basename "$dir")"
        fi
    done
}

COMPILER='warn:|error:|warning:'
run_check w1 modules "$COMPILER" W=1
run_check sparse modules "$COMPILER" C=2 CHECK="$SPARSE"
run_check smatch modules "$COMPILER" C=2 CHECK="$SMATCH -p=kernel"
# coccicheck reports "file.c:line:col: message"; it exits 0 when spatch
# fails on a file ("EXN: ..."), which leaves that file unchecked
# (spatch resolves quoted includes relative to the checked directory only:
# SPFLAGS adds the directory of kunit_irq_compat.h, as the Kbuild files do)
run_check coccinelle coccicheck '\.[ch]:[0-9]+:[0-9-]+: |^EXN:|An error occurred when attempting to transform' \
    MODE=report J="$(nproc)" SPFLAGS="-I $ROOT_PATH/kernel_tracing_library/tests/kunit"

# leave a normal build behind
(cd "$MODULE_DIR" && make -s KERNEL_SRC="$KSRC" modules) >/dev/null 2>&1 || true

echo ""
if [ "$FINDINGS" -ne 0 ]; then
    echo "FAILED: static analysis findings (logs in $OUT)"
    exit 1
fi
echo "PASSED: W=1, sparse, smatch and coccinelle report nothing"
exit 0
