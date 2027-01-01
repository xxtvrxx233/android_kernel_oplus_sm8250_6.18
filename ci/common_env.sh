#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Shared toolchain and artifact staging helpers for the CI build scripts.
set -euo pipefail

setup_ci_env() {
    KERNEL_ROOT="${GITHUB_WORKSPACE:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)}"
    cd "$KERNEL_ROOT"

    OPLUS_TARGET="${OPLUS_TARGET:-rivena}"
    BUILD_MODE="${BUILD_MODE:-release}"
    STOCK_BOOT_URL="${STOCK_BOOT_URL:-https://github.com/xxtvrxx233/android_kernel_oplus_sm8250_6.18/releases/download/sample/boot_4.19_stock-ramdisk_mysterious-kernel-dtb.img}"
    VENDOR_DLKM_BUILD_DATE="${VENDOR_DLKM_BUILD_DATE:-$(LC_ALL=C TZ=Asia/Shanghai date '+%a %b %e %H:%M:%S CST %Y')}"
    VENDOR_DLKM_BUILD_DATE_UTC="${VENDOR_DLKM_BUILD_DATE_UTC:-$(date -u +%s)}"
    if [[ -z "${VENDOR_DLKM_GIT_HASH:-}" ]]; then
        VENDOR_DLKM_GIT_HASH="${GITHUB_SHA:-$(git -C "$KERNEL_ROOT" rev-parse HEAD 2>/dev/null || true)}"
    fi
    export VENDOR_DLKM_BUILD_DATE VENDOR_DLKM_BUILD_DATE_UTC VENDOR_DLKM_GIT_HASH
    BUILD_LOG="$KERNEL_ROOT/build.log"
    DIST="$KERNEL_ROOT/dist"
    ORI_DIR="$DIST/output_ori"
    ORI_ARCHIVE="$DIST/output_ori.zip"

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
}

stage_ci_artifacts() {
    local boot_image="$1"
    local dlkm_image="$2"

    rm -rf "$DIST"
    mkdir -p "$ORI_DIR"
    cp "$boot_image" "$DIST/"
    cp "$dlkm_image" "$DIST/"
    cp "$KERNEL_ROOT/out/core/arch/arm64/boot/Image" "$ORI_DIR/Image"
    cp "$KERNEL_ROOT/out/modules/$OPLUS_TARGET/camera.ko" "$ORI_DIR/"
    cp "$KERNEL_ROOT/out/modules/$OPLUS_TARGET/msm-vidc.ko" "$ORI_DIR/"
    cp "$BUILD_LOG" "$ORI_DIR/"
    (cd "$ORI_DIR" && sha256sum Image camera.ko msm-vidc.ko build.log > SHA256SUMS)
    (cd "$DIST" && zip -q -9 -r "$ORI_ARCHIVE" output_ori)
    rm -rf "$ORI_DIR"

    echo "=== Staged artifacts ==="
    ls -lh "$DIST"
}
