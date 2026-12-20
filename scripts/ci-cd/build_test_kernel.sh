#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# Build a small test kernel for the kernel tests, for checkers no distro kernel
# ships with (KCSAN, ...), for the host architecture or cross-compiled for
# another one (CLLTK_KERNEL_ARCH: x86_64, aarch64, s390x), which QEMU then
# emulates.
#
#   build_test_kernel.sh <profile> [<output dir>]
#
# Without an output dir the kernel goes to the layout step_kernel_test.sh
# looks up: $CLLTK_KERNELS_ROOT/<arch>/<profile>-<version> (default root
# build/kernels; the container images use /opt/clltk-kernels).
#
# Config: defconfig + kvm_guest.config + tests/kernel_configs/base.config +
# tests/kernel_configs/<profile>.config. Every option of the fragments is
# verified after olddefconfig: kconfig drops an option silently when its
# dependencies are missing, which would build a kernel without the checker.
#
# Output (what step_kernel_test.sh <profile> expects in CLLTK_KTEST_KERNEL_DIR):
#   <output dir>/vmlinuz   bootable image
#   <output dir>/build/    minimal tree for out-of-tree modules, made by the
#                          kernel's own scripts/package/install-extmod-build
#                          (as distro kernel-devel packages), plus
#                          lib/kunit/kunit.ko
#
# Kernels before 6.7 have no install-extmod-build, and for a cross build it
# would rebuild the host tools for the target: there the output keeps the
# source and build tree (<output dir>/src, <output dir>/build) without the
# objects, which is what out-of-tree modules need.
#
# A fragment may set make variables for the kernel build in a comment line,
# e.g. "# clltk-make: LLVM=1" (KMSAN needs clang); step_kernel_test.sh builds
# the modules with the same compiler.
#
# Environment:
#   CLLTK_KERNEL_VERSION  kernel.org version (default and known versions below,
#                         with their sha256)
#   CLLTK_KERNEL_SHA256   sha256 of linux-<version>.tar.xz (required for a
#                         version not in the list below)
#   CLLTK_KERNEL_TARBALL  use this tarball instead of downloading
#   CLLTK_KERNEL_ARCH     target architecture (default: the host's)
#
# The output also has <output dir>/arch (target architecture) and
# <output dir>/make.vars (make variables for building modules against it:
# ARCH, CROSS_COMPILE or LLVM=1).

set -euo pipefail
# relative to this script: it also runs inside a container build, without git
ROOT_PATH=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)

PROFILE="${1:?usage: $0 <profile> [<output dir>]}"
OUT_ARG="${2:-}"
CONFIGS="$ROOT_PATH/kernel_tracing_library/tests/kernel_configs"
[ -f "$CONFIGS/$PROFILE.config" ] || {
    echo "no config fragment $CONFIGS/$PROFILE.config" >&2
    exit 2
}

TARGET_ARCH="${CLLTK_KERNEL_ARCH:-$(uname -m)}"
case "$TARGET_ARCH" in
x86_64) KARCH=x86_64 IMAGE_TARGET=bzImage IMAGE_PATH=arch/x86/boot/bzImage ;;
aarch64) KARCH=arm64 IMAGE_TARGET=Image IMAGE_PATH=arch/arm64/boot/Image ;;
s390x) KARCH=s390 IMAGE_TARGET=bzImage IMAGE_PATH=arch/s390/boot/bzImage ;;
*)
    echo "unsupported arch $TARGET_ARCH" >&2
    exit 1
    ;;
esac

# known versions: the default (current stable) and the longterm kernels the
# local deep tests build (sha256 from kernel.org's sha256sums.asc)
DEFAULT_VERSION=7.3.6
declare -A KNOWN_SHA256=(
    [7.3.6]=8183d475a76a0faffa92d6cd500af421f589dfd0300a0f1060bb875e11d45723
    [6.18.68]=9d7f704852de64d324b3583de3c639762895dfb4a00ef788a7109ac6591e340b
    [6.12.122]=9996dbb27157f37ead16b49d64fef540a5a49e87165aeb129dd088d1dfc18f3a
    [6.6.165]=d843e7bf83dda952fd3630f3eca90130898c96727af8801eaf12b5b27d6b4d08
)
VERSION="${CLLTK_KERNEL_VERSION:-$DEFAULT_VERSION}"
if [ -n "$OUT_ARG" ]; then
    OUT="$(realpath -m "$OUT_ARG")"
else
    OUT="$(realpath -m "${CLLTK_KERNELS_ROOT:-$ROOT_PATH/build/kernels}/$TARGET_ARCH/$PROFILE-$VERSION")"
fi
SHA256="${CLLTK_KERNEL_SHA256:-${KNOWN_SHA256[$VERSION]:-}}"
[ -n "$SHA256" ] || {
    echo "unknown kernel $VERSION: set CLLTK_KERNEL_SHA256" >&2
    exit 2
}
# make variables requested by the fragment (e.g. LLVM=1)
read -r -a MAKE_VARS <<<"$(sed -n 's/^# clltk-make: //p' "$CONFIGS/$PROFILE.config")"
CROSS=0
if [ "$TARGET_ARCH" != "$(uname -m)" ]; then
    CROSS=1
    MAKE_VARS+=(ARCH="$KARCH")
    # clang is a cross compiler by itself; gcc needs the cross toolchain
    [[ " ${MAKE_VARS[*]} " == *" LLVM=1 "* ]] || MAKE_VARS+=(CROSS_COMPILE="$TARGET_ARCH-linux-gnu-")
fi
# architecture specific options (serial console, virtio transport), if any
ARCH_CONFIG=()
[ -f "$CONFIGS/arch-$TARGET_ARCH.config" ] && ARCH_CONFIG=("$CONFIGS/arch-$TARGET_ARCH.config")

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
TARBALL="${CLLTK_KERNEL_TARBALL:-$WORK/linux-$VERSION.tar.xz}"
if [ ! -f "$TARBALL" ]; then
    echo "downloading linux-$VERSION..."
    curl -sfL -o "$TARBALL" "https://cdn.kernel.org/pub/linux/kernel/v${VERSION%%.*}.x/linux-$VERSION.tar.xz"
fi
echo "$SHA256  $TARBALL" | sha256sum -c --quiet - || {
    echo "checksum mismatch for $TARBALL" >&2
    exit 1
}

rm -rf "$OUT"
mkdir -p "$OUT"
tar -xf "$TARBALL" -C "$WORK"
SRC="$WORK/linux-$VERSION"
BUILD="$WORK/build"
EXTMOD_BUILD=1
# Before 6.7 there is no install-extmod-build; for a cross build it would
# rebuild the host tools for the target. Both keep the source and build tree.
if [ "$CROSS" = 1 ] || [ ! -x "$SRC/scripts/package/install-extmod-build" ]; then
    # keep source and build tree, out-of-tree modules use both
    EXTMOD_BUILD=0
    mv "$SRC" "$OUT/src"
    SRC="$OUT/src"
    BUILD="$OUT/build"
fi
kmake() { make -s -C "$SRC" O="$BUILD" "${MAKE_VARS[@]}" "$@"; }

echo "configuring ($PROFILE)..."
kmake defconfig
kmake kvm_guest.config
ARCH="$KARCH" "$SRC/scripts/kconfig/merge_config.sh" -m -O "$BUILD" "$BUILD/.config" \
    "$CONFIGS/base.config" "${ARCH_CONFIG[@]}" "$CONFIGS/$PROFILE.config" >/dev/null
"$SRC/scripts/config" --file "$BUILD/.config" --set-str LOCALVERSION "-clltk-$PROFILE"
kmake olddefconfig

# every requested option must have survived olddefconfig
missing=0
while read -r line; do
    if [[ "$line" =~ ^(CONFIG_[A-Z0-9_]+)=(.*)$ ]]; then
        grep -qx "${BASH_REMATCH[1]}=${BASH_REMATCH[2]}" "$BUILD/.config" || {
            echo "config: wanted $line, got: $(grep "^${BASH_REMATCH[1]}=\|# ${BASH_REMATCH[1]} " "$BUILD/.config" || echo unset)" >&2
            missing=1
        }
    elif [[ "$line" =~ ^#\ (CONFIG_[A-Z0-9_]+)\ is\ not\ set$ ]]; then
        if grep -q "^${BASH_REMATCH[1]}=" "$BUILD/.config"; then
            echo "config: wanted ${BASH_REMATCH[1]} unset, got: $(grep "^${BASH_REMATCH[1]}=" "$BUILD/.config")" >&2
            missing=1
        fi
    fi
done < <(cat "$CONFIGS/base.config" "${ARCH_CONFIG[@]}" "$CONFIGS/$PROFILE.config")
[ "$missing" -eq 0 ] || exit 1

echo "building linux-$VERSION-clltk-$PROFILE ($(nproc) jobs)..."
START=$SECONDS
kmake -j"$(nproc)" "$IMAGE_TARGET" modules
echo "build took $((SECONDS - START))s"
cp "$BUILD/$IMAGE_PATH" "$OUT/vmlinuz"

if [ "$EXTMOD_BUILD" = 1 ]; then
    # only what out-of-tree modules need, like a distro kernel-devel package
    make -s -C "$BUILD" "${MAKE_VARS[@]}" run-command \
        KBUILD_RUN_COMMAND="$SRC/scripts/package/install-extmod-build $OUT/build"
    install -D -m 0644 "$BUILD/lib/kunit/kunit.ko" "$OUT/build/lib/kunit/kunit.ko"
else
    # whole tree kept: drop what out-of-tree modules do not need, the objects
    # and archives of the kernel itself and every module but kunit (keeps
    # the tree a fraction of its size, e.g. for a container image)
    find "$BUILD" \( -name '*.o' -o -name '*.a' -o -name '.*.cmd' -o -name '*.mod.c' \) \
        -not -path "$BUILD/scripts/*" -delete
    find "$BUILD" -name '*.ko' -not -path "$BUILD/lib/kunit/kunit.ko" -delete
    rm -f "$BUILD/vmlinux" "$BUILD/vmlinux.o"
fi
echo "$TARGET_ARCH" >"$OUT/arch"
printf '%s\n' "${MAKE_VARS[@]}" >"$OUT/make.vars"
echo "kernel: $OUT/vmlinuz ($TARGET_ARCH), module build tree: $OUT/build ($(du -sh "$OUT" | cut -f1) in total)"
