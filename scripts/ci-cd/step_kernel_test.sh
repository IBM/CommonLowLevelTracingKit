#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# CI Step: kernel tracing tests in QEMU on a distro kernel.
#
#   step_kernel_test.sh [stock|debug|<self-built profile>]
#
# Profiles with prebuilt Fedora kernels (no kernel build):
#   stock  Fedora "kernel": what production systems run (no CONFIG_CONSTRUCTORS,
#          so registration goes through the module notifier).
#   debug  Fedora "kernel-debug": KASAN, lockdep (PROVE_LOCKING,
#          PROVE_RAW_LOCK_NESTING), DEBUG_ATOMIC_SLEEP, kmemleak, DEBUG_OBJECTS,
#          lockup detectors, CONFIG_CONSTRUCTORS. The kernel's own checkers
#          report rule violations; this script only collects them.
# Self-built profiles: every config fragment
# kernel_tracing_library/tests/kernel_configs/<profile>.config (see there:
# kcsan, full, rt, gcov, kmsan). The kernel is taken from
# CLLTK_KTEST_KERNEL_DIR, else /opt/clltk-kernels/<arch>/<profile>-<version>
# (prebuilt in a kernel-<profile> container image), else
# build/kernels/<arch>/<profile>-<version>, which is built with
# build_test_kernel.sh on first use. CLLTK_KERNEL_VERSION selects the kernel
# version (e.g. a longterm kernel, see build_test_kernel.sh).
#   kcsan: only races that involve clltk code count; races inside the kernel
#   itself are listed.
#   gcov: also writes a line coverage report of the clltk kernel code
#   (<out>/coverage/).
#
# Every KUnit suite runs in its own boot, so a panic or lockdep's
# "report only the first problem" rule in one suite cannot hide another. Each
# boot loads kunit, clltk_kernel_tracing.ko (built with CLLTK_KUNIT=1, carries
# the internal suites) and clltk_kunit_test.ko (uses clltk like any traced
# module), unloads everything and runs a kmemleak scan (debug). A separate
# end-to-end boot loads/unloads the example module repeatedly and copies the
# trace files out; they are decoded on the host.
#
# FAILS on: build errors, KUnit "not ok", missing suites, any kernel report
# (BUG, WARNING, KASAN, lockdep, leaks, ...), clltk error messages, a hang or
# panic, or traces that cannot be decoded.
#
# Environment:
#   CLLTK_KTEST_CYCLES   example module load/unload cycles (default 10)
#   CLLTK_KTEST_TIMEOUT  seconds per boot (default 300; a hang shows as timeout)
#   CLLTK_KTEST_SMP      guest CPUs (default 2)
#   CLLTK_KTEST_FILTER   only run suites matching this glob, e.g. "clltk_context",
#                        or single cases, e.g. "clltk_context.ctx_dynamic"
#                        (default: all suites plus the end-to-end boot)
#   CLLTK_KTEST_JOBS     boots in parallel (default nproc / SMP, at most what
#                        the available memory holds with 2.5 GB per guest)
#   CLLTK_KTEST_OUT      output directory (default build/kernel_test/<profile>)
#   CLLTK_KTEST_SKIP_INSTALL=1  do not install packages
#   CLLTK_KTEST_KERNEL_DIR      self-built kernel (vmlinuz + build/)
#   CLLTK_KERNEL_VERSION        version of a self-built kernel
#   CLLTK_KTEST_REPEAT   boot every KUnit suite this many times (default 1)
#   CLLTK_KTEST_COVERAGE_MIN  gcov kernels: fail below this line coverage (percent)
#   CLLTK_KTEST_FAULT_POINTS  failslab kernels: fault injection boots, one per
#                        allocation of the module load (default 0; about 400
#                        reach every allocation); filter "faults" runs only
#                        these
#   CLLTK_KTEST_FAULT_FIRST   first allocation to fail (default 1)
#
# Exit: 0 = passed, 1 = failed

set -euo pipefail
ROOT_PATH=$(git rev-parse --show-toplevel)
cd "${ROOT_PATH}"

PROFILE="${1:-stock}"
CONFIGS="kernel_tracing_library/tests/kernel_configs"
VERSION_SUFFIX=""
# guest architecture: the host's, or another one under emulation (self-built
# kernels only, cross-compiled by build_test_kernel.sh)
ARCH="${CLLTK_KTEST_ARCH:-$(uname -m)}"
ARCH_SUFFIX=""
[ "$ARCH" != "$(uname -m)" ] && ARCH_SUFFIX="-$ARCH"
case "$PROFILE" in
stock | debug)
    [ -z "$ARCH_SUFFIX" ] || {
        echo "profile $PROFILE uses the host's distro kernel: no CLLTK_KTEST_ARCH=$ARCH" >&2
        exit 2
    }
    KVARIANT=""
    [ "$PROFILE" = debug ] && KVARIANT=debug
    ;;
*)
    if [ "$PROFILE" = base ] || [[ "$PROFILE" == arch-* ]] || [ ! -f "$CONFIGS/$PROFILE.config" ]; then
        echo "usage: $0 [stock|debug|<profile with $CONFIGS/<profile>.config>]" >&2
        exit 2
    fi
    KVERSION="${CLLTK_KERNEL_VERSION:-$(sed -n 's/^DEFAULT_VERSION=//p' scripts/ci-cd/build_test_kernel.sh)}"
    [ -n "${CLLTK_KERNEL_VERSION:-}" ] && VERSION_SUFFIX="-$KVERSION"
    # a prebuilt kernel (container images kernel-<profile>..., see
    # container.Dockerfile) under the same layout as the local cache
    PREBUILT="/opt/clltk-kernels/$ARCH/$PROFILE-$KVERSION"
    if [ -n "${CLLTK_KTEST_KERNEL_DIR:-}" ]; then
        KDIR="$(realpath -m "$CLLTK_KTEST_KERNEL_DIR")"
    elif [ -f "$PREBUILT/vmlinuz" ]; then
        KDIR="$PREBUILT"
    else
        KDIR="$(realpath -m "build/kernels/$ARCH/$PROFILE-$KVERSION")"
        if [ ! -f "$KDIR/vmlinuz" ]; then
            echo "building the $PROFILE kernel $KVERSION into $KDIR (once)..."
            CLLTK_KERNEL_VERSION="$KVERSION" CLLTK_KERNEL_ARCH="$ARCH" \
                scripts/ci-cd/build_test_kernel.sh "$PROFILE" "$KDIR" ||
                { echo "FAIL: building the $PROFILE kernel failed" >&2; exit 1; }
        fi
    fi
    ;;
esac

CYCLES="${CLLTK_KTEST_CYCLES:-10}"
TIMEOUT="${CLLTK_KTEST_TIMEOUT:-300}"
SMP="${CLLTK_KTEST_SMP:-2}"
GUEST_MEM_MB=2048
FILTER="${CLLTK_KTEST_FILTER:-}"
REPEAT="${CLLTK_KTEST_REPEAT:-1}"
OUT="$(realpath -m "${CLLTK_KTEST_OUT:-build/kernel_test/$PROFILE$VERSION_SUFFIX$ARCH_SUFFIX}")"

echo "========================================"
echo "CI Step: Kernel Tests ($PROFILE$VERSION_SUFFIX$ARCH_SUFFIX)"
echo "========================================"

rm -rf "$OUT"
mkdir -p "$OUT"

# ----------------------------------------------------------------------------
# packages
# ----------------------------------------------------------------------------
# The guest runs a kernel of $ARCH: with KVM (same architecture as the host)
# at native speed, otherwise under software emulation.
case "$ARCH" in
x86_64)
    QEMU_PKG=qemu-system-x86-core QEMU_BIN=qemu-system-x86_64
    MACHINE=(-M pc) CONSOLE=ttyS0
    ;;
aarch64)
    QEMU_PKG=qemu-system-aarch64-core QEMU_BIN=qemu-system-aarch64
    # gic-version=max: the best interrupt controller the host (KVM) or the
    # emulation (TCG) offers
    MACHINE=(-M virt,gic-version=max) CONSOLE=ttyAMA0
    ;;
s390x)
    QEMU_PKG=qemu-system-s390x-core QEMU_BIN=qemu-system-s390x
    # the serial port is the SCLP console; disks attach to the channel subsystem
    MACHINE=(-M s390-ccw-virtio) CONSOLE=ttysclp0
    ;;
*)
    echo "unsupported arch $ARCH" >&2
    exit 1
    ;;
esac
PKGS=("$QEMU_PKG" busybox cpio tar xz zstd python3-pytz)
if [ -z "${KDIR:-}" ]; then
    KPKG_PREFIX="kernel${KVARIANT:+-$KVARIANT}"
    PKGS+=("$KPKG_PREFIX-core" "$KPKG_PREFIX-devel" "$KPKG_PREFIX-modules-core"
        "$KPKG_PREFIX-modules-internal")
fi
# the kernel-test container image has them all (CONTAINER_TARGET=kernel-test)
if rpm -q "${PKGS[@]}" >/dev/null 2>&1; then
    CLLTK_KTEST_SKIP_INSTALL=1
fi
if [ "${CLLTK_KTEST_SKIP_INSTALL:-0}" != 1 ]; then
    # --refresh: the container caches dnf metadata, which can reference
    # already pruned kernel packages; retry rides out mirror hiccups
    for attempt in 1 2 3; do
        if dnf -y --refresh --setopt=install_weak_deps=False install "${PKGS[@]}" >/dev/null; then
            break
        fi
        if [ "$attempt" -eq 3 ]; then
            echo "package install failed after $attempt attempts" >&2
            exit 1
        fi
        dnf -y clean expire-cache >/dev/null 2>&1 || true
        sleep 15
    done
fi

if [ -n "${KDIR:-}" ]; then
    # self-built kernel (build_test_kernel.sh)
    KSRC="$KDIR/build"
    VMLINUZ="$KDIR/vmlinuz"
    KUNIT_KO="$KSRC/lib/kunit/kunit.ko"
    [ -f "$VMLINUZ" ] && [ -f "$KSRC/Module.symvers" ] && [ -f "$KUNIT_KO" ] || {
        echo "no $PROFILE kernel in $KDIR; build one with:" >&2
        echo "  ./scripts/ci-cd/build_test_kernel.sh $PROFILE $KDIR" >&2
        exit 1
    }
    KVER="$(cat "$KSRC/include/config/kernel.release")"
else
    # newest version that has a bootable image, a build tree and kunit.ko
    KVER=""
    SUFFIX="${KVARIANT:++$KVARIANT}"
    for d in $(ls -d /usr/src/kernels/*"$SUFFIX" 2>/dev/null | sort -V -r); do
        v=$(basename "$d")
        [ -z "$KVARIANT" ] && [[ "$v" == *+* ]] && continue
        if [ -f "/lib/modules/$v/vmlinuz" ] && ls /lib/modules/"$v"/internal/lib/kunit/kunit.ko* >/dev/null 2>&1; then
            KVER=$v
            break
        fi
    done
    [ -n "$KVER" ] || {
        echo "no matching kernel image + build tree + kunit.ko for profile $PROFILE" >&2
        exit 1
    }
    KSRC="/usr/src/kernels/$KVER"
    VMLINUZ="/lib/modules/$KVER/vmlinuz"
    KUNIT_KO=$(ls /lib/modules/"$KVER"/internal/lib/kunit/kunit.ko*)
fi
echo "kernel: $KVER"

# QEMU boots an x86 bzImage directly. An arm64 distro vmlinuz is an EFI zboot
# image: a small EFI stub with the compressed kernel Image as payload, which
# QEMU cannot boot without firmware - unpack the Image (header: "zimg" at
# offset 4, payload offset and size at 8 and 12, compression name at 24).
if [ "$ARCH" = aarch64 ] && [ "$(head -c 8 "$VMLINUZ" | tail -c 4)" = zimg ]; then
    IMAGE="$OUT/Image"
    python3 - "$VMLINUZ" "$IMAGE" <<'PY'
import gzip, subprocess, sys
data = open(sys.argv[1], "rb").read()
offset = int.from_bytes(data[8:12], "little")
size = int.from_bytes(data[12:16], "little")
kind = data[24:56].split(b"\0")[0].decode()
payload = data[offset:offset + size]
if kind == "gzip":
    image = gzip.decompress(payload)
elif kind == "zstd":
    image = subprocess.run(["zstd", "-qdc"], input=payload, check=True, capture_output=True).stdout
else:
    raise SystemExit(f"unsupported EFI zboot compression {kind!r}")
open(sys.argv[2], "wb").write(image)
PY
    VMLINUZ="$IMAGE"
fi

# ----------------------------------------------------------------------------
# build
# ----------------------------------------------------------------------------
FAILED=0
fail() {
    echo "FAIL: $*" | tee -a "$OUT/findings.txt"
    FAILED=1
}

# modules are built like the kernel: with clang if it was (LLVM=1), and with
# coverage instrumentation on a gcov kernel
KCONFIG="$KSRC/include/config/auto.conf"
KMAKE_VARS=()
if [ -n "${KDIR:-}" ] && [ -f "$KDIR/make.vars" ]; then
    # as the kernel was built: ARCH and CROSS_COMPILE or LLVM=1
    mapfile -t KMAKE_VARS <"$KDIR/make.vars"
    if [ -f "$KDIR/arch" ] && [ "$(cat "$KDIR/arch")" != "$ARCH" ]; then
        echo "kernel in $KDIR is for $(cat "$KDIR/arch"), not $ARCH" >&2
        exit 1
    fi
elif grep -q '^CONFIG_CC_IS_CLANG=y' "$KCONFIG"; then
    KMAKE_VARS+=(LLVM=1)
fi
GCOV=0
if grep -q '^CONFIG_GCOV_KERNEL=y' "$KCONFIG"; then
    GCOV=1
    KMAKE_VARS+=(GCOV_PROFILE=y)
fi

build() {
    # cd instead of make -C: the module Makefile derives repo paths from $(PWD)
    (cd kernel_tracing_library/src && make -s clean KERNEL_SRC="$KSRC" "${KMAKE_VARS[@]}" &&
        make -j"$(nproc)" CLLTK_KUNIT=1 KERNEL_SRC="$KSRC" "${KMAKE_VARS[@]}" modules) &&
        make -C "$KSRC" M="$ROOT_PATH/kernel_tracing_library/tests/kunit" clean &&
        make -C "$KSRC" M="$ROOT_PATH/kernel_tracing_library/tests/kunit" -j"$(nproc)" \
            "${KMAKE_VARS[@]}" \
            KBUILD_EXTRA_SYMBOLS="$ROOT_PATH/kernel_tracing_library/src/Module.symvers" modules &&
        make -C "$KSRC" M="$ROOT_PATH/examples/simple_kernel_module" clean &&
        make -C "$KSRC" M="$ROOT_PATH/examples/simple_kernel_module" -j"$(nproc)" \
            "${KMAKE_VARS[@]}" \
            KBUILD_EXTRA_SYMBOLS="$ROOT_PATH/kernel_tracing_library/src/Module.symvers" modules
}
echo "building modules..."
if ! build >"$OUT/build.log" 2>&1; then
    grep -E "error|Error" "$OUT/build.log" | head -20 || true
    fail "module build against $KVER failed (see $OUT/build.log)"
    exit 1
fi
grep -E "warning:" "$OUT/build.log" | grep -v "pahole version" >"$OUT/build_warnings.txt" || true
if [ -s "$OUT/build_warnings.txt" ]; then
    cat "$OUT/build_warnings.txt"
    fail "compiler warnings in module build"
fi

# ----------------------------------------------------------------------------
# boots: one per KUnit suite (a panic or lockdep's first-report-only rule in
# one suite must not hide findings of another), plus one end-to-end boot
# ----------------------------------------------------------------------------
SUITES=(clltk_sync clltk_file clltk_init clltk_dynamic clltk_error clltk_api clltk_context clltk_smp clltk_kthread)
BOOTS=()
for s in "${SUITES[@]}"; do
    [[ -z "$FILTER" || "$s" == ${FILTER%%.*} ]] || continue
    if [ "$REPEAT" -le 1 ]; then
        BOOTS+=("$s=$s")
    else
        # boot name <suite>#<n>: same suite, separate boot
        for ((r = 1; r <= REPEAT; r++)); do BOOTS+=("$s#$r=$s"); done
    fi
done
[ -z "$FILTER" ] && BOOTS+=("e2e=-")
# fault injection boot on kernels with failslab (the full profile); also on
# its own with CLLTK_KTEST_FILTER=faults
FAULT_FIRST="${CLLTK_KTEST_FAULT_FIRST:-1}"
FAULT_POINTS="${CLLTK_KTEST_FAULT_POINTS:-0}"
if [[ -z "$FILTER" || "$FILTER" == faults ]] && grep -q '^CONFIG_FAILSLAB=y' "$KCONFIG"; then
    for ((n = FAULT_FIRST; n < FAULT_FIRST + FAULT_POINTS; n++)); do BOOTS+=("faults#$n=@faults"); done
fi

COMMON="$OUT/common"
mkdir -p "$COMMON"/{bin,dev,proc,sys,tmp}
if [ -z "$ARCH_SUFFIX" ]; then
    cp "$(command -v busybox)" "$COMMON/bin/busybox"
else
    # The guest needs a statically linked busybox of its own architecture.
    # Fedora has none for every architecture (none at all for s390x); Alpine's
    # busybox-static package exists for x86_64, aarch64 and s390x. Downloaded
    # once, from the current Alpine stable release.
    BB="build/kernels/$ARCH/busybox"
    if [ ! -s "$BB" ]; then
        ALPINE="https://dl-cdn.alpinelinux.org/alpine/latest-stable/main/$ARCH"
        BB_TMP=$(mktemp -d)
        curl -sfL -o "$BB_TMP/index.tar.gz" "$ALPINE/APKINDEX.tar.gz"
        tar -xzf "$BB_TMP/index.tar.gz" -C "$BB_TMP" APKINDEX
        BB_VERSION=$(awk '/^P:busybox-static$/ {found = 1} found && /^V:/ {print substr($0, 3); exit}' "$BB_TMP/APKINDEX")
        curl -sfL -o "$BB_TMP/busybox.apk" "$ALPINE/busybox-static-$BB_VERSION.apk"
        # an apk is a series of gzip compressed tar streams
        tar -xzf "$BB_TMP/busybox.apk" -C "$BB_TMP" bin/busybox.static 2>/dev/null || true
        mkdir -p "$(dirname "$BB")"
        cp "$BB_TMP/bin/busybox.static" "$BB" 2>/dev/null || true
        rm -rf "$BB_TMP"
    fi
    file "$BB" | grep -qE "statically linked|static-pie linked" || {
        echo "FAIL: no static $ARCH busybox in $BB (got: $(file -b "$BB" 2>&1))" >&2
        rm -f "$BB"
        exit 1
    }
    cp "$BB" "$COMMON/bin/busybox"
fi
case "$KUNIT_KO" in
*.xz) xz -dc "$KUNIT_KO" >"$COMMON/kunit.ko" ;;
*.zst) zstd -qdc "$KUNIT_KO" >"$COMMON/kunit.ko" ;;
*) cp "$KUNIT_KO" "$COMMON/kunit.ko" ;;
esac
cp kernel_tracing_library/src/clltk_kernel_tracing.ko "$COMMON/clltk.ko"
cp kernel_tracing_library/tests/kunit/clltk_kunit_test.ko "$COMMON/clltk_kunit_test.ko"
cp examples/simple_kernel_module/simple_tracing_test.ko "$COMMON/example.ko"

# make_fault_init <n>: fault injection boot (failslab kernels). The n-th
# allocation of the insmod task that loads the example module fails
# (/proc/self/fail-nth); boots for n = 1..CLLTK_KTEST_FAULT_POINTS cover every
# allocation on that path once: the kernel's module loader first, then clltk's
# registration of the module. clltk treats an allocation failure as
# unrecoverable (panic, by contract), so that is an accepted end of a boot; any
# other report is a finding.
make_fault_init() {
    cat <<INIT
#!/bin/busybox sh
export PATH=/bin
busybox mount -t proc proc /proc
busybox mount -t sysfs sysfs /sys
busybox mount -t devtmpfs devtmpfs /dev
busybox mount -t tmpfs tmpfs /tmp
busybox mount -t debugfs debugfs /sys/kernel/debug
stage() { busybox echo "CLLTK_STAGE \$*" > /dev/kmsg; }
stage kunit
# clltk.ko carries its KUnit suites (CLLTK_KUNIT=1) and needs kunit.ko; no suite runs
busybox insmod /kunit.ko enable=1 filter_glob=clltk_no_suite
stage clltk_kernel_tracing
busybox insmod /clltk.ko tracing_path=/tmp/ || busybox echo "CLLTK_INSMOD_FAILED clltk" > /dev/kmsg
# sleeping allocations too (GFP_KERNEL), and no fault messages with stack dumps
busybox echo N > /sys/kernel/debug/failslab/ignore-gfp-wait
busybox echo 0 > /sys/kernel/debug/failslab/verbose
stage fault_nth $1
if busybox sh -c 'busybox echo $1 > /proc/self/fail-nth; exec busybox insmod /example.ko' 2>/dev/null; then
    busybox rmmod simple_tracing_test || busybox echo "CLLTK_RMMOD_FAILED example" > /dev/kmsg
fi
stage unload_clltk
busybox rmmod clltk_kernel_tracing || busybox echo "CLLTK_RMMOD_FAILED clltk" > /dev/kmsg
stage done
busybox echo CLLTK_DONE > /dev/kmsg
busybox poweroff -f
INIT
}

# make_init <kunit filter> <example load/unload cycles>
make_init() {
    cat <<INIT
#!/bin/busybox sh
export PATH=/bin
busybox mount -t proc proc /proc
busybox mount -t sysfs sysfs /sys
busybox mount -t devtmpfs devtmpfs /dev
busybox mount -t tmpfs tmpfs /tmp
busybox mount -t debugfs debugfs /sys/kernel/debug
stage() { busybox echo "CLLTK_STAGE \$*" > /dev/kmsg; }
stage kunit
# kunit is a module here: its parameters go to insmod, not the kernel command line
busybox insmod /kunit.ko enable=1 filter_glob=$1
if [ $2 -gt 0 ]; then
    # a tracing_path that does not exist must fail the load, nothing else
    stage bad_tracing_path
    if busybox insmod /clltk.ko tracing_path=/does/not/exist 2>/dev/null; then
        busybox echo "CLLTK_BADPATH_FAILED module loaded with a missing tracing_path" > /dev/kmsg
        busybox rmmod clltk_kernel_tracing
    fi
fi
stage clltk_kernel_tracing
busybox insmod /clltk.ko tracing_path=/tmp/ || busybox echo "CLLTK_INSMOD_FAILED clltk" > /dev/kmsg
stage clltk_kunit_test
busybox insmod /clltk_kunit_test.ko tracing_path=/tmp || busybox echo "CLLTK_INSMOD_FAILED clltk_kunit_test" > /dev/kmsg
busybox rmmod clltk_kunit_test || busybox echo "CLLTK_RMMOD_FAILED clltk_kunit_test" > /dev/kmsg
stage example_cycles $2
i=0
while [ \$i -lt $2 ]; do
    busybox insmod /example.ko || busybox echo "CLLTK_INSMOD_FAILED example" > /dev/kmsg
    busybox rmmod simple_tracing_test || busybox echo "CLLTK_RMMOD_FAILED example" > /dev/kmsg
    i=\$((i + 1))
done
stage copy_traces
busybox tar cf /dev/vda -C /tmp . 2>/dev/null
busybox sync
stage unload_clltk
busybox rmmod clltk_kernel_tracing || busybox echo "CLLTK_RMMOD_FAILED clltk" > /dev/kmsg
if [ -e /sys/kernel/debug/kmemleak ]; then
    stage kmemleak
    busybox echo scan > /sys/kernel/debug/kmemleak
    busybox sleep 2
    busybox echo scan > /sys/kernel/debug/kmemleak
    # line by line: /dev/kmsg rejects writes longer than one log line
    while IFS= read -r line; do busybox echo "\$line" > /dev/kmsg; done < /sys/kernel/debug/kmemleak
fi
if [ -d /sys/kernel/debug/gcov ]; then
    # coverage of the modules (kept after unload, gcov_persist): debugfs files
    # report size 0, so copy them by content before archiving
    stage gcov
    busybox mkdir -p /tmp/gcov
    for f in \$(busybox find /sys/kernel/debug/gcov -name '*.gcda' | busybox grep clltk-workspace-base); do
        d=/tmp/gcov/\$(busybox dirname \${f#/sys/kernel/debug/gcov/})
        busybox mkdir -p \$d
        busybox cat \$f > \$d/\$(busybox basename \$f)
    done
    busybox tar cf /dev/vdb -C /tmp/gcov . 2>/dev/null
    busybox sync
fi
stage done
busybox echo CLLTK_DONE > /dev/kmsg
busybox poweroff -f
INIT
}

CMDLINE="console=$CONSOLE panic=-1 rdinit=/init"
# debug and self-built kernels: report every KASAN finding, enable kmemleak,
# and the most preemption points where the kernel lets us choose
[ "$PROFILE" != stock ] && CMDLINE+=" kasan_multi_shot kmemleak=on preempt=full"
ACCEL=(-cpu max)
# pointer authentication with the QARMA algorithm is slow to emulate
[ "$ARCH" = aarch64 ] && ACCEL=(-cpu max,pauth-impdef=on)
if [ -w /dev/kvm ] && [ -z "$ARCH_SUFFIX" ]; then
    ACCEL=(-enable-kvm -cpu host)
    KVM=1
    echo "KVM: yes"
else
    KVM=0
    echo "KVM: no (software emulation, slower)"
fi
# The arm64 debug kernel uses KASAN_HW_TAGS, which needs the memory tagging
# extension (MTE). The emulated CPU has it with mte=on; under KVM only if the
# host CPU has it. Without MTE, KASAN switches itself off (checked below).
if [ "$ARCH" = aarch64 ] && [ "$KVM" = 0 ]; then
    MACHINE=("${MACHINE[0]}" "${MACHINE[1]},mte=on")
fi

# run_boot <name> <kunit filter> <cycles>
run_boot() {
    local dir="$OUT/$1"
    mkdir -p "$dir"
    cp -a "$COMMON" "$dir/initramfs"
    if [ "$2" = "@faults" ]; then
        make_fault_init "$3" >"$dir/initramfs/init"
    else
        make_init "$2" "$3" >"$dir/initramfs/init"
    fi
    chmod +x "$dir/initramfs/init"
    (cd "$dir/initramfs" && find . | cpio -o -H newc 2>/dev/null) >"$dir/initramfs.cpio"
    rm -rf "$dir/initramfs"
    local start=$SECONDS
    for attempt in 1 2; do
        truncate -s 0 "$dir/traces.img"
        truncate -s 128M "$dir/traces.img"
        local gcov_disk=()
        if [ "$GCOV" = 1 ]; then
            truncate -s 0 "$dir/gcov.img"
            truncate -s 64M "$dir/gcov.img"
            gcov_disk=(-drive "file=$dir/gcov.img,format=raw,if=virtio")
        fi
        timeout "$TIMEOUT" "$QEMU_BIN" "${MACHINE[@]}" -m "${GUEST_MEM_MB}M" -smp "$SMP" -nodefaults -no-user-config \
            -display none -serial "file:$dir/console.log" -no-reboot "${ACCEL[@]}" \
            -kernel "$VMLINUZ" -initrd "$dir/initramfs.cpio" \
            -append "$CMDLINE" -drive "file=$dir/traces.img,format=raw,if=virtio" "${gcov_disk[@]}" \
            >"$dir/qemu.log" 2>&1 || true
        # The init script marks its first stage before anything of clltk is
        # loaded. A guest that never got there hung while booting the kernel
        # (seen with software emulation): an infrastructure problem, retried
        # once. Every failure after that point counts.
        grep -q "CLLTK_STAGE" "$dir/console.log" && break
        echo "  boot $1: kernel did not reach init (attempt $attempt)"
        cp "$dir/console.log" "$dir/console.attempt$attempt.log"
    done
    echo "  boot $1 took $((SECONDS - start))s"
}

# parallel boots: one per SMP CPUs, and no more than the memory holds - every
# guest may use GUEST_MEM_MB (debug kernels with KASAN do), and a host that
# swaps makes every boot time out
if [ -z "${CLLTK_KTEST_JOBS:-}" ]; then
    JOBS=$(($(nproc) / SMP))
    MEM_AVAILABLE_MB=$(awk '/^MemAvailable:/ {print int($2 / 1024)}' /proc/meminfo)
    MEM_JOBS=$((MEM_AVAILABLE_MB / (GUEST_MEM_MB + 512)))
    [ "$MEM_JOBS" -lt "$JOBS" ] && JOBS=$MEM_JOBS
else
    JOBS=$CLLTK_KTEST_JOBS
fi
[ "$JOBS" -ge 1 ] || JOBS=1
echo "running ${#BOOTS[@]} boot(s), $JOBS in parallel, timeout ${TIMEOUT}s each..."
START=$SECONDS
for b in "${BOOTS[@]}"; do
    name=${b%%=*}
    if [ "$name" = e2e ]; then
        run_boot e2e "clltk_no_suite" "$CYCLES" &
    elif [[ "$name" == faults#* ]]; then
        run_boot "$name" "@faults" "${name#faults#}" &
    else
        run_boot "$name" "${FILTER:-${b#*=}}" 0 &
    fi
    while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do sleep 1; done
done
wait
echo "all boots took $((SECONDS - START))s"

# ----------------------------------------------------------------------------
# results
# ----------------------------------------------------------------------------
echo ""
python3 scripts/ci-cd/kernel_test_report.py "$OUT" "${BOOTS[@]}" || FAILED=1

# a checker that did not start reports nothing: a KASAN kernel must not pass
# without KASAN running
if grep -q '^CONFIG_KASAN=y' "$KCONFIG"; then
    first_log="$OUT/${BOOTS[0]%%=*}/console.log"
    if ! grep -q "KernelAddressSanitizer initialized" "$first_log"; then
        if [ "$ARCH" = aarch64 ] && [ "$KVM" = 1 ]; then
            echo "WARNING: KASAN is off: the host CPU has no MTE, which KASAN_HW_TAGS needs"
        else
            fail "KASAN did not start in the debug kernel (see $first_log)"
        fi
    fi
fi

# end-to-end: trace files written by the kernel must decode on the host
if [ -z "$FILTER" ]; then
    E2E="$OUT/e2e"
    mkdir -p "$E2E/traces"
    tar xf "$E2E/traces.img" -C "$E2E/traces" 2>/dev/null || true
    TRACE_COUNT=$(find "$E2E/traces" -name '*.clltk_ktrace' | wc -l)
    echo ""
    echo "e2e: $TRACE_COUNT trace file(s) copied out of the guest"
    if [ "$TRACE_COUNT" -eq 0 ]; then
        fail "e2e: no trace files copied out of the guest"
    elif ! python3 decoder_tool/python/clltk_decoder.py "$E2E/traces" -o "$E2E/decoded.txt" >"$E2E/decode.log" 2>&1; then
        tail -5 "$E2E/decode.log"
        fail "e2e: decoding kernel trace files failed (see $E2E/decode.log)"
    else
        for expect in "func bar 1023" "init_clltk_simple_trace" "tracepoint " "dump " "created at module init"; do
            grep -q "$expect" "$E2E/decoded.txt" || fail "e2e: decoded traces miss \"$expect\""
        done
        echo "e2e: decoded $(wc -l <"$E2E/decoded.txt") lines"
    fi
fi

# coverage (gcov kernel): every boot wrote the .gcda files of the modules to
# its second disk, under the absolute path of the objects. Put each boot's
# files next to the .gcno files of the build, capture, and merge all boots.
if [ "$GCOV" = 1 ]; then
    COV="$OUT/coverage"
    mkdir -p "$COV"
    LCOV_OPTS=(--quiet --ignore-errors inconsistent,mismatch,unused,empty,negative,source)
    infos=()
    for b in "${BOOTS[@]}"; do
        name=${b%%=*}
        [ -f "$OUT/$name/gcov.img" ] || continue
        rm -rf "$OUT/$name/gcov"
        mkdir -p "$OUT/$name/gcov"
        tar xf "$OUT/$name/gcov.img" -C "$OUT/$name/gcov" 2>/dev/null || continue
        find "$ROOT_PATH/kernel_tracing_library" "$ROOT_PATH/tracing_library" \
            "$ROOT_PATH/examples" -name '*.gcda' -delete
        (cd "$OUT/$name/gcov" && find . -name '*.gcda' | while read -r f; do cp "$f" "/${f#./}"; done)
        if lcov "${LCOV_OPTS[@]}" --capture --directory "$ROOT_PATH/kernel_tracing_library" \
            --directory "$ROOT_PATH/tracing_library/source" -o "$COV/$name.info" 2>>"$COV/lcov.log"; then
            infos+=(-a "$COV/$name.info")
        fi
    done
    find "$ROOT_PATH/kernel_tracing_library" "$ROOT_PATH/tracing_library" -name '*.gcda' -delete
    if [ ${#infos[@]} -gt 0 ] &&
        lcov "${LCOV_OPTS[@]}" "${infos[@]}" -o "$COV/all.info" 2>>"$COV/lcov.log" &&
        lcov "${LCOV_OPTS[@]}" --extract "$COV/all.info" '*/kernel_tracing_library/src/*' \
            '*/tracing_library/source/*' -o "$COV/clltk.info" 2>>"$COV/lcov.log"; then
        genhtml --quiet --ignore-errors source,inconsistent -o "$COV/html" "$COV/clltk.info" >/dev/null 2>&1 || true
        echo ""
        echo "coverage of the clltk kernel code (html: $COV/html/index.html):"
        lcov --summary "$COV/clltk.info" 2>/dev/null | grep -E "lines|functions|branches" | tee "$COV/summary.txt"
        # coverage gate: the line coverage must not fall below the minimum
        if [ -n "${CLLTK_KTEST_COVERAGE_MIN:-}" ]; then
            LINES=$(sed -n 's/.*lines[ .]*: *\([0-9.]*\)%.*/\1/p' "$COV/summary.txt")
            if [ -z "$LINES" ] || awk -v l="$LINES" -v m="$CLLTK_KTEST_COVERAGE_MIN" 'BEGIN { exit !(l < m) }'; then
                fail "gcov: line coverage ${LINES:-unknown}% is below the minimum of ${CLLTK_KTEST_COVERAGE_MIN}%"
            else
                echo "coverage gate: ${LINES}% >= ${CLLTK_KTEST_COVERAGE_MIN}%"
            fi
        fi
    else
        fail "gcov: no coverage data collected (see $COV/lcov.log)"
    fi
fi

echo ""
if [ "$FAILED" -ne 0 ]; then
    echo "FAILED ($PROFILE), details: $OUT/summary.md"
    [ -s "$OUT/findings.txt" ] && sort -u "$OUT/findings.txt"
    exit 1
fi
echo "PASSED ($PROFILE): kernel tests"
exit 0
