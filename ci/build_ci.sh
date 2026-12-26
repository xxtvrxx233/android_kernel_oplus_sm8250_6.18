#!/usr/bin/env bash
set -euo pipefail

KERNEL_ROOT="${GITHUB_WORKSPACE:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)}"
cd "$KERNEL_ROOT"

OPLUS_TARGET="${OPLUS_TARGET:-rivena}"
BUILD_MODE="${BUILD_MODE:-release}"
STOCK_BOOT_URL="${STOCK_BOOT_URL:-https://github.com/xxtvrxx233/android_kernel_oplus_sm8250_6.18/releases/download/sample/boot_4.19_stock-ramdisk_mysterious-kernel-dtb.img}"
BUILD_LOG="$KERNEL_ROOT/build.log"
BOOT_IMAGE="$KERNEL_ROOT/out/images/boot-rivena-6.18.img"

if command -v clang >/dev/null 2>&1; then
    clang_real="$(readlink -f "$(command -v clang)")"
    export LIBCLANG_PATH="$(dirname "$(dirname "$clang_real")")/lib"
fi
if command -v bindgen >/dev/null 2>&1; then
    export BINDGEN="$(command -v bindgen)"
fi
if command -v rustc >/dev/null 2>&1; then
    export RUST_BIN_DIR="$(dirname "$(command -v rustc)")"
fi
if command -v ccache >/dev/null 2>&1; then
    # CC is only expanded by shell recipes; HOSTCC is also passed to rustc
    # as -Clinker=$(HOSTCC), so it must remain a single executable name.
    export CC="ccache clang"
    export HOSTCC="clang"
    export HOSTCXX="clang++"
fi

: > "$BUILD_LOG"

echo "=== Fetch stock boot donor ==="
mkdir -p "$KERNEL_ROOT/ci-assets"
curl -fL --retry 3 --retry-delay 2 -o "$KERNEL_ROOT/ci-assets/boot.img" "$STOCK_BOOT_URL"
ls -lh "$KERNEL_ROOT/ci-assets/boot.img"
sha256sum "$KERNEL_ROOT/ci-assets/boot.img"

echo "=== Build kernel ==="
OPLUS_TARGET="$OPLUS_TARGET" BUILD_MODE="$BUILD_MODE" \
    "$KERNEL_ROOT/build.sh" core 2>&1 | tee -a "$BUILD_LOG"

echo "=== Build modules ==="
OPLUS_TARGET="$OPLUS_TARGET" BUILD_MODE="$BUILD_MODE" KDIR="$KERNEL_ROOT/out/core" \
    "$KERNEL_ROOT/build.sh" modules 2>&1 | tee -a "$BUILD_LOG"

echo "=== Pack boot image ==="
OPLUS_TARGET="$OPLUS_TARGET" "$KERNEL_ROOT/build.sh" pack-boot \
    --stock-boot "$KERNEL_ROOT/ci-assets/boot.img" \
    --kernel-image "$KERNEL_ROOT/out/core/arch/arm64/boot/Image" \
    --out "$BOOT_IMAGE" 2>&1 | tee -a "$BUILD_LOG"

if command -v ccache >/dev/null 2>&1; then
    ccache -s 2>&1 | tee -a "$BUILD_LOG" || true
fi

echo "=== Stage artifacts ==="
rm -rf "$KERNEL_ROOT/dist"
mkdir -p "$KERNEL_ROOT/dist"
cp "$BOOT_IMAGE" "$KERNEL_ROOT/dist/"
cp "$KERNEL_ROOT/out/core/arch/arm64/boot/Image" "$KERNEL_ROOT/dist/Image"
cp "$KERNEL_ROOT/out/modules/$OPLUS_TARGET/camera.ko" "$KERNEL_ROOT/dist/"
cp "$KERNEL_ROOT/out/modules/$OPLUS_TARGET/msm-vidc.ko" "$KERNEL_ROOT/dist/"
cp "$BUILD_LOG" "$KERNEL_ROOT/dist/"
(cd "$KERNEL_ROOT/dist" && sha256sum boot-rivena-6.18.img Image camera.ko msm-vidc.ko build.log > SHA256SUMS)

echo "Build complete"
