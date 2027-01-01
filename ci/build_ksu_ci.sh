#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

KERNEL_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
# shellcheck source=ci/common_env.sh
source "$KERNEL_ROOT/ci/common_env.sh"
setup_ci_env

BOOT_IMAGE="$KERNEL_ROOT/out/images/boot_rivena_6.18_ksu.img"
DLKM_IMAGE="$KERNEL_ROOT/out/images/vendor_dlkm.img"

echo "=== Fetch stock boot donor ==="
mkdir -p "$KERNEL_ROOT/ci-assets"
curl -fL --retry 3 --retry-delay 2 -o "$KERNEL_ROOT/ci-assets/boot.img" "$STOCK_BOOT_URL"
ls -lh "$KERNEL_ROOT/ci-assets/boot.img"
sha256sum "$KERNEL_ROOT/ci-assets/boot.img"

echo "=== Integrate BakaSU ==="
curl -LSs "https://raw.githubusercontent.com/Baka-SU/BakaSU/main/kernel/setup.sh" | bash 2>&1 | tee -a "$BUILD_LOG"
if [ ! -e drivers/kernelsu/Kconfig ]; then
    echo "error: BakaSU setup did not create drivers/kernelsu/Kconfig" >&2
    exit 1
fi
if ! grep -qF 'source "drivers/kernelsu/Kconfig"' drivers/Kconfig; then
    printf '\nsource "drivers/kernelsu/Kconfig"\n' >> drivers/Kconfig
fi
if ! grep -qF 'obj-$(CONFIG_KSU) += kernelsu/' drivers/Makefile; then
    printf '\nobj-$(CONFIG_KSU) += kernelsu/\n' >> drivers/Makefile
fi

KSU_FRAGMENT="${RUNNER_TEMP:-/tmp}/sm8250_ksu.fragment"
cat > "$KSU_FRAGMENT" <<'EOF'
CONFIG_KSU=y
CONFIG_KSU_TRACEPOINT_HOOK=y
EOF
export EXTRA_CONFIG_FRAGMENT="$KSU_FRAGMENT"

echo "=== Build kernel (KSU) ==="
OPLUS_TARGET="$OPLUS_TARGET" BUILD_MODE="$BUILD_MODE" \
    "$KERNEL_ROOT/build.sh" core 2>&1 | tee -a "$BUILD_LOG"
for cfg in CONFIG_KSU=y CONFIG_KSU_TRACEPOINT_HOOK=y; do
    grep -qx "$cfg" "$KERNEL_ROOT/out/core/.config" || {
        echo "error: missing $cfg in out/core/.config" >&2
        exit 1
    }
done

echo "=== Build modules ==="
OPLUS_TARGET="$OPLUS_TARGET" BUILD_MODE="$BUILD_MODE" KDIR="$KERNEL_ROOT/out/core" \
    "$KERNEL_ROOT/build.sh" modules 2>&1 | tee -a "$BUILD_LOG"

echo "=== Pack boot image ==="
OPLUS_TARGET="$OPLUS_TARGET" "$KERNEL_ROOT/build.sh" pack-boot \
    --stock-boot "$KERNEL_ROOT/ci-assets/boot.img" \
    --kernel-image "$KERNEL_ROOT/out/core/arch/arm64/boot/Image" \
    --out "$BOOT_IMAGE" 2>&1 | tee -a "$BUILD_LOG"

echo "=== Pack vendor_dlkm image (lz4hc) ==="
OPLUS_TARGET="$OPLUS_TARGET" "$KERNEL_ROOT/build.sh" pack-vendor-dlkm \
    --module-dir "$KERNEL_ROOT/out/modules/$OPLUS_TARGET" \
    --out "$DLKM_IMAGE" \
    --build-date "$VENDOR_DLKM_BUILD_DATE" \
    --build-date-utc "$VENDOR_DLKM_BUILD_DATE_UTC" \
    --git-hash "$VENDOR_DLKM_GIT_HASH" 2>&1 | tee -a "$BUILD_LOG"

if command -v ccache >/dev/null 2>&1; then
    ccache -s 2>&1 | tee -a "$BUILD_LOG" || true
fi

stage_ci_artifacts "$BOOT_IMAGE" "$DLKM_IMAGE"

echo "Build complete"
