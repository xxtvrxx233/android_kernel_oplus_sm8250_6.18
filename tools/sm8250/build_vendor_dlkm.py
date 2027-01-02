#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build an EROFS vendor_dlkm image containing the 6.18 out-of-tree modules."""

import argparse, hashlib, io, re, shutil, subprocess, sys, tarfile, tempfile
from datetime import datetime, timedelta, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
MODULE_SUBDIR = "lib/modules/6.18"
SELINUX_LABEL = "u:object_r:vendor_file:s0"
# Platform plat_file_contexts labels /vendor_dlkm/etc(/.*)? as vendor_configs_file.
ETC_SELINUX_LABEL = "u:object_r:vendor_configs_file:s0"
BUILD_PROP_TEMPLATE = REPO_ROOT / "boards" / "common" / "build_vendor_dlkm.prop"
BUILD_PROP_SUBDIR = "etc"

CST = timezone(timedelta(hours=8), "CST")
WEEKDAYS = ("Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun")
MONTHS = ("Jan", "Feb", "Mar", "Apr", "May", "Jun",
          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec")


def module_list(target: str) -> list[str]:
    paths = [
        REPO_ROOT / "boards" / "common" / "modules.vendor.common",
        REPO_ROOT / "boards" / target / "modules.vendor",
    ]
    modules: list[str] = []
    for path in paths:
        if not path.is_file():
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            name = line.strip()
            if name and not name.startswith("#") and name not in modules:
                modules.append(name)
    return modules


def default_build_date() -> str:
    now = datetime.now(CST)
    return (f"{WEEKDAYS[now.weekday()]} {MONTHS[now.month - 1]} {now.day:2d} "
            f"{now.hour:02d}:{now.minute:02d}:{now.second:02d} CST {now.year}")


def default_git_hash() -> str:
    try:
        out = subprocess.check_output(
            ["git", "-C", str(REPO_ROOT), "rev-parse", "HEAD"],
            text=True, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return ""
    return out.strip()


def render_build_prop(build_date: str, build_date_utc: str, git_hash: str) -> str:
    if not re.fullmatch(r"[0-9]+", build_date_utc):
        raise SystemExit("error: --build-date-utc must be Unix epoch seconds (integer)")
    if not re.fullmatch(r"[0-9a-fA-F]{7,64}", git_hash):
        raise SystemExit("error: --git-hash must be a 7-64 char hex git commit hash")
    for name, value in (("build date", build_date), ("git hash", git_hash)):
        if any(c in value for c in "\r\n"):
            raise SystemExit(f"error: {name} must not contain newlines")
    if not build_date.strip():
        raise SystemExit("error: --build-date must not be empty")

    template = BUILD_PROP_TEMPLATE
    if not template.is_file():
        raise SystemExit(f"error: missing build.prop template: {template}")
    text = template.read_text(encoding="utf-8")
    values = {
        "ro.vendor_dlkm.build.date": build_date,
        "ro.vendor_dlkm.build.date.utc": build_date_utc,
        "ro.vendor_dlkm.build.git_hash": git_hash,
    }
    for key, value in values.items():
        pattern = re.compile(rf"^{re.escape(key)}=.*$", re.MULTILINE)
        if len(pattern.findall(text)) != 1:
            raise SystemExit(
                f"error: template {template} must contain exactly one '{key}=' line")
        text = pattern.sub(lambda _m, k=key, v=value: f"{k}={v}", text, count=1)
    return text


def build_tar(src_root: Path, out_tar: Path) -> None:
    entries: list[tuple[str, Path, int, str, str]] = [
        (".", src_root, 0o755, "dir", SELINUX_LABEL),
        (BUILD_PROP_SUBDIR, src_root / BUILD_PROP_SUBDIR, 0o755, "dir", ETC_SELINUX_LABEL),
        (f"{BUILD_PROP_SUBDIR}/build.prop", src_root / BUILD_PROP_SUBDIR / "build.prop",
         0o600, "file", ETC_SELINUX_LABEL),
        ("lib", src_root / "lib", 0o755, "dir", SELINUX_LABEL),
        ("lib/modules", src_root / "lib" / "modules", 0o755, "dir", SELINUX_LABEL),
        (MODULE_SUBDIR, src_root / MODULE_SUBDIR, 0o755, "dir", SELINUX_LABEL),
    ]
    mod_dir = src_root / MODULE_SUBDIR
    for path in sorted(mod_dir.iterdir()):
        entries.append((f"{MODULE_SUBDIR}/{path.name}", path, 0o644, "file", SELINUX_LABEL))

    with tarfile.open(out_tar, "w", format=tarfile.PAX_FORMAT) as tf:
        for arcname, path, mode, kind, label in entries:
            ti = tarfile.TarInfo(arcname)
            ti.uid = 0
            ti.gid = 0
            ti.uname = "root"
            ti.gname = "root"
            ti.mode = mode
            ti.mtime = 0
            ti.pax_headers = {"SCHILY.xattr.security.selinux": label}
            if kind == "dir":
                ti.type = tarfile.DIRTYPE
                tf.addfile(ti)
            else:
                data = path.read_bytes()
                ti.size = len(data)
                ti.type = tarfile.REGTYPE
                tf.addfile(ti, io.BytesIO(data))


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--target", required=True)
    p.add_argument("--module-dir", required=True, type=Path)
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--compressor", default="lz4hc,9",
                   help="mkfs.erofs compressor spec (default: lz4hc,9)")
    p.add_argument("--build-date", default=None,
                   help="ro.vendor_dlkm.build.date (default: current time in CST)")
    p.add_argument("--build-date-utc", default=None,
                   help="ro.vendor_dlkm.build.date.utc as Unix epoch seconds (default: now)")
    p.add_argument("--git-hash", default=None,
                   help="ro.vendor_dlkm.build.git_hash (default: git HEAD)")
    args = p.parse_args()

    mkfs = shutil.which("mkfs.erofs")
    if not mkfs:
        raise SystemExit("error: mkfs.erofs not found in PATH")

    modules = module_list(args.target)
    for name in modules:
        ko = args.module_dir / name
        if not ko.is_file():
            raise SystemExit(f"error: missing built module: {ko}")

    build_date = args.build_date if args.build_date is not None else default_build_date()
    build_date_utc = (args.build_date_utc if args.build_date_utc is not None
                      else str(int(datetime.now(timezone.utc).timestamp())))
    git_hash = args.git_hash if args.git_hash is not None else default_git_hash()
    build_prop = render_build_prop(build_date, build_date_utc, git_hash)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="sm8250_vendor_dlkm_") as tmp:
        tp = Path(tmp)
        root = tp / "root"
        mod_dir = root / MODULE_SUBDIR
        mod_dir.mkdir(parents=True)
        for name in modules:
            shutil.copy2(args.module_dir / name, mod_dir / name)
            (mod_dir / name).chmod(0o644)
        (mod_dir / "modules.load").write_text("\n".join(modules) + "\n", encoding="ascii")
        (mod_dir / "modules.load").chmod(0o644)
        (mod_dir / "modules.dep").write_text("".join(f"{name}:\n" for name in modules),
                                            encoding="ascii")
        (mod_dir / "modules.dep").chmod(0o644)
        etc_dir = root / BUILD_PROP_SUBDIR
        etc_dir.mkdir(parents=True)
        (etc_dir / "build.prop").write_text(build_prop, encoding="utf-8")
        (etc_dir / "build.prop").chmod(0o600)
        tar_path = tp / "vendor_dlkm.tar"
        build_tar(root, tar_path)
        cmd = [mkfs, "--tar=f", "--all-root", "--force-uid=0", "--force-gid=0",
               "-T", "0", "-L", "vendor_dlkm", f"-z{args.compressor}",
               str(args.out), str(tar_path)]
        subprocess.run(cmd, check=True)

    sha256 = hashlib.sha256(args.out.read_bytes()).hexdigest()
    print(f"Built vendor_dlkm image ({args.target}): {args.out} "
          f"({args.out.stat().st_size} B, sha256={sha256})")


if __name__ == "__main__":
    main()
