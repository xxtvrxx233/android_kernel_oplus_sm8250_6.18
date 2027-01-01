#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build an EROFS vendor_dlkm image containing the 6.18 out-of-tree modules."""

import argparse, hashlib, io, shutil, subprocess, sys, tarfile, tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
MODULE_SUBDIR = "lib/modules/6.18"
SELINUX_LABEL = "u:object_r:vendor_file:s0"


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


def build_tar(src_root: Path, out_tar: Path) -> None:
    entries: list[tuple[str, Path, int, str]] = [
        (".", src_root, 0o755, "dir"),
        ("lib", src_root / "lib", 0o755, "dir"),
        ("lib/modules", src_root / "lib" / "modules", 0o755, "dir"),
        (MODULE_SUBDIR, src_root / MODULE_SUBDIR, 0o755, "dir"),
    ]
    mod_dir = src_root / MODULE_SUBDIR
    for path in sorted(mod_dir.iterdir()):
        entries.append((f"{MODULE_SUBDIR}/{path.name}", path, 0o644, "file"))

    with tarfile.open(out_tar, "w", format=tarfile.PAX_FORMAT) as tf:
        for arcname, path, mode, kind in entries:
            ti = tarfile.TarInfo(arcname)
            ti.uid = 0
            ti.gid = 0
            ti.uname = "root"
            ti.gname = "root"
            ti.mode = mode
            ti.mtime = 0
            ti.pax_headers = {"SCHILY.xattr.security.selinux": SELINUX_LABEL}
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
    args = p.parse_args()

    mkfs = shutil.which("mkfs.erofs")
    if not mkfs:
        raise SystemExit("error: mkfs.erofs not found in PATH")

    modules = module_list(args.target)
    for name in modules:
        ko = args.module_dir / name
        if not ko.is_file():
            raise SystemExit(f"error: missing built module: {ko}")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="sm8250_vendor_dlkm_") as tmp:
        tp = Path(tmp)
        mod_dir = tp / "root" / MODULE_SUBDIR
        mod_dir.mkdir(parents=True)
        for name in modules:
            shutil.copy2(args.module_dir / name, mod_dir / name)
            (mod_dir / name).chmod(0o644)
        (mod_dir / "modules.load").write_text("\n".join(modules) + "\n", encoding="ascii")
        (mod_dir / "modules.load").chmod(0o644)
        (mod_dir / "modules.dep").write_text("".join(f"{name}:\n" for name in modules),
                                            encoding="ascii")
        (mod_dir / "modules.dep").chmod(0o644)
        tar_path = tp / "vendor_dlkm.tar"
        build_tar(tp / "root", tar_path)
        cmd = [mkfs, "--tar=f", "--all-root", "--force-uid=0", "--force-gid=0",
               "-T", "0", "-L", "vendor_dlkm", f"-z{args.compressor}",
               str(args.out), str(tar_path)]
        subprocess.run(cmd, check=True)

    sha256 = hashlib.sha256(args.out.read_bytes()).hexdigest()
    print(f"Built vendor_dlkm image ({args.target}): {args.out} "
          f"({args.out.stat().st_size} B, sha256={sha256})")


if __name__ == "__main__":
    main()
