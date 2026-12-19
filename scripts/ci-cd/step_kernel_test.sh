#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# CI Step: kernel tracing tests in QEMU on a distro kernel.
#
#   step_kernel_test.sh [stock|debug|kcsan]
#
# Profiles (both use prebuilt Fedora kernels, no kernel build):
#   stock  Fedora "kernel": what production systems run (no CONFIG_CONSTRUCTORS,
#          so registration goes through the module notifier).
#   debug  Fedora "kernel-debug": KASAN, lockdep (PROVE_LOCKING,
#          PROVE_RAW_LOCK_NESTING), DEBUG_ATOMIC_SLEEP, kmemleak, DEBUG_OBJECTS,
#          lockup detectors, CONFIG_CONSTRUCTORS. The kernel's own checkers
#          report rule violations; this script only collects them.
#   kcsan  self-built kernel with KCSAN (data races), see build_test_kernel.sh;
#          taken from CLLTK_KTEST_KERNEL_DIR (default /opt/clltk-kernels/kcsan,
#          where the kernel-test container image has it). Only races that
#          involve clltk code count; races inside the kernel itself are listed.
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
#   CLLTK_KTEST_JOBS     boots in parallel (default nproc / SMP)
#   CLLTK_KTEST_OUT      output directory (default build/kernel_test/<profile>)
#   CLLTK_KTEST_SKIP_INSTALL=1  do not install packages
#   CLLTK_KTEST_KERNEL_DIR      self-built kernel for kcsan (vmlinuz + build/)
#
# Exit: 0 = passed, 1 = failed

set -euo pipefail
ROOT_PATH=$(git rev-parse --show-toplevel)
cd "${ROOT_PATH}"

PROFILE="${1:-stock}"
case "$PROFILE" in
stock) KVARIANT="" ;;
debug) KVARIANT="debug" ;;
kcsan) KDIR="$(realpath -m "${CLLTK_KTEST_KERNEL_DIR:-/opt/clltk-kernels/$PROFILE}")" ;;
*)
	echo "usage: $0 [stock|debug|kcsan]" >&2
	exit 2
	;;
esac

CYCLES="${CLLTK_KTEST_CYCLES:-10}"
TIMEOUT="${CLLTK_KTEST_TIMEOUT:-300}"
SMP="${CLLTK_KTEST_SMP:-2}"
FILTER="${CLLTK_KTEST_FILTER:-}"
OUT="$(realpath -m "${CLLTK_KTEST_OUT:-build/kernel_test/$PROFILE}")"

echo "========================================"
echo "CI Step: Kernel Tests ($PROFILE)"
echo "========================================"

rm -rf "$OUT"
mkdir -p "$OUT"

# ----------------------------------------------------------------------------
# packages
# ----------------------------------------------------------------------------
ARCH=$(uname -m)
# The guest runs the distro kernel of the host architecture; with KVM it runs
# at native speed, without KVM under software emulation.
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

build() {
	# cd instead of make -C: the module Makefile derives repo paths from $(PWD)
	(cd kernel_tracing_library/src && make -s clean KERNEL_SRC="$KSRC" &&
		make -j"$(nproc)" CLLTK_KUNIT=1 KERNEL_SRC="$KSRC" modules) &&
		make -C "$KSRC" M="$ROOT_PATH/kernel_tracing_library/tests/kunit" clean &&
		make -C "$KSRC" M="$ROOT_PATH/kernel_tracing_library/tests/kunit" -j"$(nproc)" \
			KBUILD_EXTRA_SYMBOLS="$ROOT_PATH/kernel_tracing_library/src/Module.symvers" modules &&
		make -C "$KSRC" M="$ROOT_PATH/examples/simple_kernel_module" clean &&
		make -C "$KSRC" M="$ROOT_PATH/examples/simple_kernel_module" -j"$(nproc)" \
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
	[[ -z "$FILTER" || "$s" == ${FILTER%%.*} ]] && BOOTS+=("$s=$s")
done
[ -z "$FILTER" ] && BOOTS+=("e2e=-")

COMMON="$OUT/common"
mkdir -p "$COMMON"/{bin,dev,proc,sys,tmp}
cp "$(command -v busybox)" "$COMMON/bin/busybox"
case "$KUNIT_KO" in
*.xz) xz -dc "$KUNIT_KO" >"$COMMON/kunit.ko" ;;
*.zst) zstd -qdc "$KUNIT_KO" >"$COMMON/kunit.ko" ;;
*) cp "$KUNIT_KO" "$COMMON/kunit.ko" ;;
esac
cp kernel_tracing_library/src/clltk_kernel_tracing.ko "$COMMON/clltk.ko"
cp kernel_tracing_library/tests/kunit/clltk_kunit_test.ko "$COMMON/clltk_kunit_test.ko"
cp examples/simple_kernel_module/simple_tracing_test.ko "$COMMON/example.ko"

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
	busybox cat /sys/kernel/debug/kmemleak > /dev/kmsg
fi
stage done
busybox echo CLLTK_DONE > /dev/kmsg
busybox poweroff -f
INIT
}

CMDLINE="console=$CONSOLE panic=-1 rdinit=/init"
[ "$PROFILE" = debug ] && CMDLINE+=" kasan_multi_shot kmemleak=on preempt=full"
ACCEL=(-cpu max)
# pointer authentication with the QARMA algorithm is slow to emulate
[ "$ARCH" = aarch64 ] && ACCEL=(-cpu max,pauth-impdef=on)
if [ -w /dev/kvm ]; then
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
	make_init "$2" "$3" >"$dir/initramfs/init"
	chmod +x "$dir/initramfs/init"
	(cd "$dir/initramfs" && find . | cpio -o -H newc 2>/dev/null) >"$dir/initramfs.cpio"
	rm -rf "$dir/initramfs"
	local start=$SECONDS
	for attempt in 1 2; do
		truncate -s 0 "$dir/traces.img"
		truncate -s 128M "$dir/traces.img"
		timeout "$TIMEOUT" "$QEMU_BIN" "${MACHINE[@]}" -m 2G -smp "$SMP" -nodefaults -no-user-config \
			-display none -serial "file:$dir/console.log" -no-reboot "${ACCEL[@]}" \
			-kernel "$VMLINUZ" -initrd "$dir/initramfs.cpio" \
			-append "$CMDLINE" -drive "file=$dir/traces.img,format=raw,if=virtio" \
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

JOBS="${CLLTK_KTEST_JOBS:-$(($(nproc) / SMP))}"
[ "$JOBS" -ge 1 ] || JOBS=1
echo "running ${#BOOTS[@]} boot(s), $JOBS in parallel, timeout ${TIMEOUT}s each..."
START=$SECONDS
for b in "${BOOTS[@]}"; do
	name=${b%%=*}
	if [ "$name" = e2e ]; then
		run_boot e2e "clltk_no_suite" "$CYCLES" &
	else
		run_boot "$name" "${FILTER:-$name}" 0 &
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

# a checker that did not start reports nothing: the debug profile must not
# pass without KASAN
if [ "$PROFILE" = debug ]; then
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

echo ""
if [ "$FAILED" -ne 0 ]; then
	echo "FAILED ($PROFILE), details: $OUT/summary.md"
	[ -s "$OUT/findings.txt" ] && sort -u "$OUT/findings.txt"
	exit 1
fi
echo "PASSED ($PROFILE): kernel tests"
exit 0
