# SM8250 Linux 6.18 Unified Kernel — rivena Fork Agent Guidelines

## 1. Canonical Repository & Scope
- **Authoritative repo (fork)**: `xxtvrxx233/android_kernel_oplus_sm8250_6.18` (remote `origin`, branch `main`). All fork work — core kernel, Device Trees, defconfig fragments, out-of-tree modules (`modules/camera/`, `modules/msm_vidc/`, `modules/oplus/`), board descriptors (`boards/`), CI (`.github/workflows/`, `ci/`), and build/pack tooling (`tools/sm8250/`, `build.sh`) — **must be edited directly in this repository**.
- **Upstream**: `toraidl/android_kernel_oneplus_sm8250_6.18` (remote `toraidl`). Treat it as a read/merge source only (merge `toraidl/main` into `main`); never push fork work there.
- **Primary device**: `rivena` — Realme GT Master Explorer (`RMX3366`), project ID `21615`, SM8250, AMB655X panel, S6SY792 touch, PM8008, RK826 charging, SDX55M, out-of-tree modules delivered through `vendor_dlkm`. All live device testing and verification in this fork is done on rivena.
- Upstream-registered targets `kebab` (`19805`), `findx3` (`20061`) and the other family projects in `tools/sm8250/target_profiles.json` stay in the shared multi-DTB build and must keep compiling, but are not hardware-validated in this fork.

## 2. Mandatory Multi-Device Architecture Rules
All registered SM8250 (Kona) targets (`rivena` / `21615` is the primary target; `kebab` / `19805`, `findx3` / `20061`, and family projects in `tools/sm8250/target_profiles.json` remain registered upstream targets) share **one core `Image`** and **one multi-DTB embedded FDT handoff table**:

1. **Zero per-device `#ifdef` in C code**:
   - Never add device-specific `#ifdef` guards or single-board `of_machine_is_compatible()` checks to `arch/`, `drivers/`, `net/`, `sound/`, or `modules/`.
   - Differentiate hardware via SoC compatibility (`of_machine_is_compatible("qcom,sm8250")`), Device Tree properties, `oplus,dtsi_no` / `oplus,project-id` lookup tables (rivena = `21615`), or runtime probing.
2. **Layered Device Tree structure (`arch/arm64/boot/dts/qcom/`)**:
   - `sm8250-oplus-common.dtsi` (+ shared subsystem `.dtsi`, e.g., `sm8250-camera.dtsi`, `sm8250-oplus-thermal.dtsi`): SoC, PMIC (`pm8150`/`pm8150b`/`pm8150l`), thermal, CVP, SDX55M, audio, USB/Type-C, and 2S charging shared across OPLUS/OnePlus/Realme SM8250 devices.
   - `sm8250-oneplus-common.dtsi`: peripherals shared by OnePlus 8/8T/9R series only (e.g., dual-Hall alert slider); rivena does not include it.
   - `sm8250-oplus-21615.dts` & `sm8250-oplus-21615-camera.dtsi`: rivena board and camera DTS (includes `sm8250-oplus-common.dtsi` + `pm8009.dtsi` / `sm8250-camera.dtsi`).
   - `sm8250-oplus-<project_id>.dts` & `sm8250-oplus-<project_id>-camera.dtsi`: strictly per-project differences (reserved-memory, panel, touch FOD bounds, flash/sensor BOM, wireless charging, kmsg_wb partition).
3. **Unified Kconfig & Board Feature Flags**:
   - Shared kernel options go in `arch/arm64/configs/sm8250_618.fragment` (+ `sm8250_debug.fragment` for `BUILD_MODE=fast`). Note `sm8250_debug.fragment` disables `CONFIG_MODVERSIONS`, ThinLTO and DWARF/BTF — `BUILD_MODE=fast` is bring-up only and cannot load the KernelSU LKM.
   - Board metadata and out-of-tree feature toggles live in `boards/<target>/board.mk` (rivena: `boards/rivena/board.mk`), `boards/<target>/modules.vendor` (rivena feature DLKMs), `OplusKernelEnvConfig.mk`, and `tools/sm8250/target_profiles.json`.
4. **Multi-DTB Build Gate (Required Before Any Commit)**:
   - Always build via `./build.sh core` (without `--single-dtb`) so **every** registered board DTB (`sm8250-oplus-21615.dtb`, `sm8250-oplus-19805.dtb`, `sm8250-oplus-20061.dtb`) compiles cleanly into `sm8250-dtb-table.inc`. `tools/sm8250/verify_core.py` rejects a table that differs from the registered DTBs or an `Image` without the embedded payload.
5. **rivena artificial `vendor_dlkm` module partition (fork-specific)**:
   - Stock rivena ROM has **no** `vendor_dlkm` partition. A dedicated `vendor_dlkm` logical partition was manually added inside the dynamic `super` partition **exclusively** for Linux 6.18 out-of-tree modules — it is not an official AOSP/stock partition (see `boards/common/build_vendor_dlkm.prop`). Create it in fastbootd with `fastboot create-logical-partition vendor_dlkm 0`; `fastboot flash vendor_dlkm <img>` sizes it to fit. Refreshing modules only requires flashing this small image instead of repacking/flashing `vendor`.
   - Image builder: `tools/sm8250/build_vendor_dlkm_erofs.py` (`./build.sh pack-vendor-dlkm`). Produces an LZ4HC-compressed EROFS image labeled `vendor_dlkm` containing:
     - `/lib/modules/6.18/{<modules>,modules.load,modules.dep}`;
     - `/etc/build.prop` with `ro.vendor_dlkm.build.date`, `ro.vendor_dlkm.build.date.utc`, `ro.vendor_dlkm.build.git_hash`.
   - Module set = `boards/common/modules.vendor.common` (`msm-vidc.ko`, `camera.ko`, `oplus_bsp_task_cpustats.ko`) + `boards/rivena/modules.vendor` (rivena feature DLKMs); the build fails if any listed `.ko` is missing from `--module-dir`.
   - SELinux labels are baked into inode xattrs: `u:object_r:vendor_file:s0` for `/lib/modules/6.18` and modules, `u:object_r:vendor_configs_file:s0` for `/etc` and `build.prop`; entries are root:root with mtime 0.
   - Mount: `/vendor_dlkm` is mounted read-only from the `vendor_dlkm` erofs partition with `wait,logical,first_stage_mount`; fstab needs both ext4 and erofs entries, without `slotselect` (rivena stock layout is A-only) and without `avb=` (`vbmeta_vendor` has no `vendor_dlkm` hashtree descriptor). `tools/sm8250/pack_boot.py` injects both entries into the stock-donor ramdisk `fstab.qcom` (after the `vendor` erofs entry) for `--target rivena` only; `/vendor/etc/fstab.qcom` on the device must carry the same entries. With TWRP-based fastbootd, TWRP `recovery.fstab` also needs a `vendor_dlkm` entry, otherwise `fastboot flash` fails with "Could not open partition" / "No such file or directory" even when `getvar is-logical:vendor_dlkm` reports `yes` (pure AOSP fastbootd maps from `super` LP metadata and does not need it).
   - Module loading: rivena's vendor `vendor_modprobe.sh` redirects 6.18 module loads (`/proc/version` `6.18.*`) to `moddir=/vendor_dlkm/lib/modules/6.18` and is a no-op on 4.19; do not relocate the 6.18 modules back under `/vendor/lib/modules/6.18`.
   - **Coexistence with upstream's generic vendor_dlkm/AnyKernel3 tooling**: upstream's `tools/sm8250/build_vendor_dlkm.py` (`./build.sh build-vendor-dlkm`) builds a 96 MiB journal-free ext4 `vendor_dlkm` image for stock vendor_dlkm-layout boards, and `tools/sm8250/pack_anykernel3.py` (`./build.sh pack-ak3`) packages an ext4 image into the multi-device AnyKernel3 zip for kebab/findx3/rivena. That ext4 path is separate from rivena's CI EROFS workflow and requires a partition large enough for the raw ext4 image; the fork's rivena CI/artifacts continue to use `pack-vendor-dlkm` (EROFS). Keep both builders: do not rename either back over the other.
   - **Upstream bundle/profile compatibility**: `pack_boot.py` defaults to bootconfig-free Boot v2 (parameters embedded in `CONFIG_CMDLINE`) and reads the fork's rivena fstab layout from `tools/sm8250/target_profiles.json` (`vendor_dlkm_fstypes`, `vendor_dlkm_avb`, `vendor_dlkm_auto_fstab`), so `--target rivena` still injects the dual ext4+erofs entries automatically with no `avb=`. `export_kernel_bundle.py` emits rivena's `bin/vendor_modprobe.sh` + tracked rivena `init.sm8250-6.18.rc`, while non-rivena boards use upstream's `bin/vendor_modprobe_618.sh` + generated rc; keep both modprobe scripts in `boards/common/vendor_618/bin/` and keep the tracked rc compatible with rivena's deployed vendor files.

## 3. Reference Kernels for Feature Porting
When porting a feature or driver from another kernel, check reference sources in this order:
1. **Local 4.19 SM8250 kernel (preferred)**: `~/Kernels/android_kernel_oplus_sm8250` — the user's own 4.19 SM8250 kernel tree (branch `mysterious-c17`). Compare rivena/OPLUS 4.19 driver code, DTS and defconfig baselines directly here first.
2. **OnePlus open-source SM8975 kernel (fallback)**: if the 4.19 tree has no suitable equivalent, consult:
   - Kernel: https://github.com/OnePlusOSS/android_kernel_common_oneplus_sm8975
   - Modules & devicetree: https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8975
   - **Do not clone these repositories locally** — disk space on this machine is very tight. Fetch only the specific file or path needed (e.g., raw file via `curl`, `gh api`, or a single-path download), and keep any fetched reference copies under gitignored `out/` or outside the repo.

## 4. Standard Build & Packaging Commands
```bash
export CLANG_PATH="/path/to/llvm/bin"
export LIBCLANG_PATH="/path/to/llvm/lib"
export RUST_BIN_DIR="/path/to/rustc-1.95.0/bin"   # CI pins Rust 1.95.0 (newer rustc rejects -Zdebug-info-for-profiling)
export BINDGEN="/path/to/bindgen"                 # CI pins bindgen 0.73.2

# `build.sh` / OplusKernelEnvConfig.mk still default OPLUS_TARGET=kebab (upstream
# default) — always pass OPLUS_TARGET=rivena explicitly.

# 1. Core Image + multi-DTB handoff table (release build; required for KSU LKM / device modules)
OPLUS_TARGET=rivena BUILD_MODE=release ./build.sh core

# 1b. Incremental Image rebuild after C-only edits (NEVER run bare `make Image` —
#     bypasses `rustavailable` and can silently strip CONFIG_RUST / CONFIG_ASHMEM)
KERNEL_OUT="$PWD/out/core" OPLUS_TARGET=rivena BUILD_MODE=release ./build.sh image

# 2. Out-of-tree modules (msm-vidc.ko + camera.ko + rivena feature DLKMs)
OPLUS_TARGET=rivena BUILD_MODE=release KDIR="$PWD/out/core" ./build.sh modules

# 3. Pack Boot v2 image for rivena. Local device builds MUST integrate KernelSU:
#    unpack the two BakaSU zips from ~/Downloads/bakasu/ and pass BOTH --ksu-init
#    and --ksu-ko; without them the booted image has no root, and pack_boot.py
#    errors if only one is given.
mkdir -p out/ksu-lkm
unzip -o ~/Downloads/bakasu/ksuinit-aarch64.zip -d out/ksu-lkm
unzip -o ~/Downloads/bakasu/aarch64-android17-6.18-kg6-lkm.zip -d out/ksu-lkm
OPLUS_TARGET=rivena ./build.sh pack-boot \
  --stock-boot /path/to/stock-boot.img \
  --kernel-image out/core/arch/arm64/boot/Image \
  --ksu-init out/ksu-lkm/ksuinit \
  --ksu-ko out/ksu-lkm/android17-6.18-kg6_kernelsu.ko \
  --out out/images/boot-rivena-6.18-ksulkm.img

# 4. Pack vendor_dlkm EROFS image (rivena out-of-tree modules)
OPLUS_TARGET=rivena ./build.sh pack-vendor-dlkm \
  --module-dir out/modules/rivena \
  --out out/images/vendor_dlkm-rivena-6.18.img
```

- **`BUILD_MODE` defaults to `fast` in `build.sh`.** `fast` merges `sm8250_debug.fragment`, which turns off `CONFIG_MODVERSIONS`, ThinLTO and DWARF/BTF (`CONFIG_DEBUG_INFO_NONE=y`). KernelSU LKM (`kernelsu.ko`) then fails to load (missing symbol version / `module_layout` CRC and vermagic mismatch), and out-of-tree modules cannot load on device. **For local builds on this machine — including debugging builds — always use `BUILD_MODE=release`, never `fast`.** Any `Image` packed into a boot image or used with the `vendor_dlkm` modules must be built with `BUILD_MODE=release`:

```bash
BUILD_MODE=release OPLUS_TARGET=rivena ./build.sh core
```

- **CI**: every push to this GitHub repository (`main`) automatically triggers `.github/workflows/build.yml` (non-KSU) and `.github/workflows/build_ksu.yml` (BakaSU integrated in-tree with tracepoint syscall-redirect hooks: `CONFIG_KSU=y` + `CONFIG_KSU_TRACEPOINT_HOOK=y`). Both run `OPLUS_TARGET=rivena BUILD_MODE=release` via `ci/build_ci.sh` / `ci/build_ksu_ci.sh`, build the multi-DTB `Image` and all out-of-tree modules, pack the boot image, and package the modules into `vendor_dlkm`. Local device packing uses the LKM (`--ksu-init`/`--ksu-ko`) flow above instead.
- **No redundant full local build before committing/pushing**: once a change has already been built and verified locally, do not re-run a full local build just for the final commit — pushing it triggers the CI release build (BakaSU kernel + out-of-tree modules + `vendor_dlkm`). Build locally only when you need an image/module to test on the device or to validate before pushing.

## 5. Device Safety, Testing & Git Discipline
- **Never** run live `rmmod` on running devices or `ioremap`/read unverified MMIO physical addresses.
- **Never** `git push`, merge PRs, or permanently flash `boot`/`vendor`/`vendor_dlkm` without explicit user approval. Iterate with `fastboot boot <boot.img>` RAM tests; permanent flashing (when approved) is done from fastbootd via `adb reboot fastboot`.
- **No porting plans or working notes in the code tree**: Never place or commit porting plans, audit reports, implementation proposals, agent handoff docs, or temporary investigation notes into the tracked kernel tree (including `Documentation/`, `Documentation/sm8250/`, or repo root). Keep all planning, audit, and handoff documents under gitignored `out/` (e.g., `out/plans/`, `out/docs/`, `out/reports/`) or outside the kernel repository.
- Follow `CONTRIBUTING.md`: atomic subsystem-prefixed commits, no binaries/secrets/host paths, no ephemeral phase/stage labels in commit subjects or code, preserve unrelated uncommitted work, and verify live under SELinux `Enforcing` before marking a subsystem `VERIFIED`.
- **Do not check `/sys/fs/pstore`**: on rivena, ramoops is never populated and `/sys/fs/pstore` is always empty, so never use it as a crash/hang evidence source.
