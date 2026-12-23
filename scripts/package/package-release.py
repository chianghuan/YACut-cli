#!/usr/bin/env python3
"""Package a bundled YACut.CLI distribution directory into a release archive + SHA256SUMS.txt."""

from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import platform
import re
import sys
import tarfile
import zipfile
from typing import List, Optional


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


def _detect_version(repo_root: pathlib.Path) -> str:
    cmake_file = repo_root / "CMakeLists.txt"
    if cmake_file.is_file():
        content = cmake_file.read_text(encoding="utf-8", errors="replace")
        m = re.search(r"project\s*\(\s*YACut\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+(?:[-+][A-Za-z0-9.]+)?)", content)
        if m:
            return m.group(1)
    return "0.0.0"


def _detect_os_name() -> str:
    sys_name = platform.system().lower()
    if sys_name.startswith("win"):
        return "windows"
    if sys_name == "darwin":
        return "macos"
    return sys_name


def _detect_arch_name() -> str:
    machine = platform.machine().lower()
    mapping = {
        "amd64": "x64",
        "x86_64": "x64",
        "arm64": "arm64",
        "aarch64": "arm64",
        "x86": "x86",
        "i386": "x86",
        "i686": "x86",
    }
    return mapping.get(machine, machine or "unknown")


def _sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _rel_posix(path: pathlib.Path, base: pathlib.Path) -> str:
    return os.path.relpath(os.path.realpath(str(path)), os.path.realpath(str(base))).replace("\\", "/")


def _create_zip(dist_dir: pathlib.Path, archive_path: pathlib.Path, top_folder: str) -> None:
    with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for item in sorted(dist_dir.rglob("*")):
            if item.is_dir():
                continue
            arcname = f"{top_folder}/{_rel_posix(item, dist_dir)}"
            zf.write(item, arcname=arcname)


def _create_targz(dist_dir: pathlib.Path, archive_path: pathlib.Path, top_folder: str) -> None:
    with tarfile.open(archive_path, "w:gz") as tf:
        for item in sorted(dist_dir.rglob("*")):
            if item.is_dir():
                continue
            arcname = f"{top_folder}/{_rel_posix(item, dist_dir)}"
            tf.add(item, arcname=arcname, recursive=False)


def _update_sha256sums(sums_file: pathlib.Path, archive_name: str, digest: str) -> None:
    entries: List[str] = []
    if sums_file.is_file():
        for line in sums_file.read_text(encoding="utf-8").splitlines():
            stripped = line.strip()
            if not stripped:
                continue
            parts = stripped.split()
            if len(parts) >= 2 and parts[-1] == archive_name:
                continue
            entries.append(stripped)
    entries.append(f"{digest}  {archive_name}")
    entries.sort(key=lambda line: line.split()[-1])
    sums_file.write_text("\n".join(entries) + "\n", encoding="utf-8", newline="\n")


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Package a YACut.CLI dist directory into a release archive with SHA256SUMS.txt."
    )
    parser.add_argument(
        "--dist-dir",
        type=pathlib.Path,
        required=True,
        help="Path to bundled dist directory (e.g. build/dist).",
    )
    parser.add_argument(
        "--out-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "dist",
        help="Output directory for release archive and SHA256SUMS.txt (default: dist).",
    )
    parser.add_argument(
        "--version",
        default=None,
        help="Release version string (default: auto-read from CMakeLists.txt).",
    )
    parser.add_argument(
        "--flavor",
        choices=("agpl", "commercial"),
        default=None,
        help="Optional license flavor suffix (agpl|commercial).",
    )
    parser.add_argument(
        "--os",
        dest="os_name",
        default=None,
        help="Override OS label (default: auto-detected windows|macos|linux).",
    )
    parser.add_argument(
        "--arch",
        default=None,
        help="Override architecture label (default: auto-detected x64|arm64).",
    )
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    dist_dir = args.dist_dir.resolve()
    out_dir = args.out_dir.resolve()

    if not dist_dir.is_dir():
        print(f"[package-release] ERROR: dist-dir does not exist: {dist_dir}", file=sys.stderr)
        return 1

    version = args.version or _detect_version(REPO_ROOT)
    os_name = (args.os_name or _detect_os_name()).lower()
    arch_name = (args.arch or _detect_arch_name()).lower()

    base_name = f"yacut-{version}-{os_name}-{arch_name}"
    if args.flavor:
        base_name = f"{base_name}-{args.flavor}"

    out_dir.mkdir(parents=True, exist_ok=True)
    if os_name == "windows":
        archive_path = out_dir / f"{base_name}.zip"
        _create_zip(dist_dir, archive_path, top_folder=base_name)
    else:
        archive_path = out_dir / f"{base_name}.tar.gz"
        _create_targz(dist_dir, archive_path, top_folder=base_name)

    digest = _sha256_file(archive_path)
    sums_file = out_dir / "SHA256SUMS.txt"
    _update_sha256sums(sums_file, archive_path.name, digest)

    size_mib = archive_path.stat().st_size / (1024.0 * 1024.0)
    print(f"[package-release] Archive : {archive_path} ({size_mib:.2f} MiB)")
    print(f"[package-release] SHA256  : {digest}")
    print(f"[package-release] Checksum: {sums_file}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
