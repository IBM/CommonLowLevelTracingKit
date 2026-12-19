#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# Build a small test kernel for the kernel tests, for checkers no distro kernel
# ships with (KCSAN, ...). Architecture: the host's (x86_64 or aarch64).
#
#   build_test_kernel.sh <profile> <output dir>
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
# Environment:
#   CLLTK_KERNEL_VERSION  kernel.org version (default below, with its sha256)
#   CLLTK_KERNEL_SHA256   sha256 of linux-<version>.tar.xz (required if the
#                         version is changed)
#   CLLTK_KERNEL_TARBALL  use this tarball instead of downloading

set -euo pipefail
# relative to this script: it also runs inside a container build, without git
ROOT_PATH=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)

PROFILE="${1:?usage: $0 <profile> <output dir>}"
OUT="$(realpath -m "${2:?usage: $0 <profile> <output dir>}")"
CONFIGS="$ROOT_PATH/kernel_tracing_library/tests/kernel_configs"
[ -f "$CONFIGS/$PROFILE.config" ] || {
	echo "no config fragment $CONFIGS/$PROFILE.config" >&2
	exit 2
}

case "$(uname -m)" in
x86_64) IMAGE_TARGET=bzImage IMAGE_PATH=arch/x86/boot/bzImage ;;
aarch64) IMAGE_TARGET=Image IMAGE_PATH=arch/arm64/boot/Image ;;
*)
	echo "unsupported arch $(uname -m)" >&2
	exit 1
	;;
esac

DEFAULT_VERSION=7.3.6
DEFAULT_SHA256=8183d475a76a0faffa92d6cd500af421f589dfd0300a0f1060bb875e11d45723
VERSION="${CLLTK_KERNEL_VERSION:-$DEFAULT_VERSION}"
if [ "$VERSION" = "$DEFAULT_VERSION" ]; then
	SHA256="${CLLTK_KERNEL_SHA256:-$DEFAULT_SHA256}"
else
	SHA256="${CLLTK_KERNEL_SHA256:?set CLLTK_KERNEL_SHA256 for kernel $VERSION}"
fi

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

echo "configuring ($PROFILE)..."
make -s -C "$SRC" O="$BUILD" defconfig
make -s -C "$SRC" O="$BUILD" kvm_guest.config
"$SRC/scripts/kconfig/merge_config.sh" -m -O "$BUILD" "$BUILD/.config" \
	"$CONFIGS/base.config" "$CONFIGS/$PROFILE.config" >/dev/null
"$SRC/scripts/config" --file "$BUILD/.config" --set-str LOCALVERSION "-clltk-$PROFILE"
make -s -C "$SRC" O="$BUILD" olddefconfig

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
done < <(cat "$CONFIGS/base.config" "$CONFIGS/$PROFILE.config")
[ "$missing" -eq 0 ] || exit 1

echo "building linux-$VERSION-clltk-$PROFILE ($(nproc) jobs)..."
START=$SECONDS
make -s -C "$SRC" O="$BUILD" -j"$(nproc)" "$IMAGE_TARGET" modules
echo "build took $((SECONDS - START))s"
cp "$BUILD/$IMAGE_PATH" "$OUT/vmlinuz"

# only what out-of-tree modules need, like a distro kernel-devel package
make -s -C "$BUILD" run-command \
	KBUILD_RUN_COMMAND="$SRC/scripts/package/install-extmod-build $OUT/build"
install -D -m 0644 "$BUILD/lib/kunit/kunit.ko" "$OUT/build/lib/kunit/kunit.ko"
echo "kernel: $OUT/vmlinuz, module build tree: $OUT/build ($(du -sh "$OUT" | cut -f1) in total)"
