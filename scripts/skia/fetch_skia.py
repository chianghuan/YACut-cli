#!/usr/bin/env python3
"""Fetch prebuilt trimmed Skia archive from YACut release artifacts and verify SHA-256.

Downloads yacut-skia-<version>-<triplet>.tar.gz into third_party/skia/prebuilt/<triplet>/
using URL template and SHA-256 checksums locked in scripts/skia/skia_version.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
from pathlib import Path
from typing import Optional, Sequence


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
PREBUILT_ROOT = REPO_ROOT / "third_party" / "skia" / "prebuilt"
VERSION_FILE = SCRIPT_DIR / "skia_version.json"


def detect_host_triplet() -> str:
    sys_name = platform.system().lower()
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64"):
        arch = "x86_64"
    elif machine in ("arm64", "aarch64"):
        arch = "arm64"
    else:
        raise RuntimeError(f"Unsupported host architecture: {machine}")

    if sys_name == "darwin":
        return f"macos-{arch}"
    if sys_name == "linux":
        return f"linux-{arch}"
    if sys_name == "windows":
        return f"windows-{arch}"
    raise RuntimeError(f"Unsupported host OS: {sys_name}")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def safe_extract_tar(tar: tarfile.TarFile, dest_dir: Path) -> None:
    dest_resolved = dest_dir.resolve()
    for member in tar.getmembers():
        member_path = (dest_resolved / member.name).resolve()
        if dest_resolved not in member_path.parents and member_path != dest_resolved:
            raise RuntimeError(f"Unsafe path in archive: {member.name}")
    tar.extractall(path=dest_resolved)


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Fetch prebuilt trimmed Skia archive for YACut.")
    parser.add_argument(
        "--triplet",
        default=None,
        help="Target triplet (e.g. macos-arm64, linux-x86_64, windows-x86_64, android-arm64-v8a, ohos-arm64-v8a).",
    )
    parser.add_argument(
        "--url",
        default=None,
        help="Override download URL for the prebuilt .tar.gz archive.",
    )
    parser.add_argument(
        "--sha256",
        default=None,
        help="Expected SHA-256 hex digest (overrides skia_version.json).",
    )
    parser.add_argument(
        "--output-root",
        type=Path,
        default=None,
        help="Destination directory (default: third_party/skia/prebuilt/<triplet>).",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Re-download even if prebuilt archive already exists locally.",
    )
    parser.add_argument(
        "--no-build-fallback",
        action="store_true",
        help="Fail instead of falling back to scripts/skia/build_skia.py when no published prebuilt exists.",
    )
    return parser.parse_args(argv)


def fallback_to_local_build(triplet: str, dest_root: Path) -> int:
    build_script = SCRIPT_DIR / "build_skia.py"
    cmd = [sys.executable, str(build_script), "--triplet", triplet, "--output-root", str(dest_root)]
    print(f"[skia-fetch] Falling back to local build: {' '.join(cmd)}", flush=True)
    return subprocess.run(cmd, check=False).returncode


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    triplet = args.triplet or detect_host_triplet()
    meta = json.loads(VERSION_FILE.read_text(encoding="utf-8"))
    version = meta["version"]
    dest_root = (args.output_root or (PREBUILT_ROOT / triplet)).resolve()
    lib_name = "yacut_skia.lib" if triplet.startswith("windows-") else "libyacut_skia.a"
    expected_lib = dest_root / "lib" / lib_name

    if expected_lib.is_file() and not args.force:
        print(f"[skia-fetch] Prebuilt Skia already present at {expected_lib}")
        return 0

    url = args.url or meta["release_url_template"].format(version=version, triplet=triplet)
    expected_sha256 = args.sha256 or meta.get("prebuilt_sha256", {}).get(triplet)
    if not expected_sha256:
        if not args.no_build_fallback:
            print(
                f"[skia-fetch] No published prebuilt SHA-256 recorded for '{triplet}' (version {version}); "
                f"building locally instead.",
                flush=True,
            )
            return fallback_to_local_build(triplet, dest_root)
        print(
            f"ERROR: No published SHA-256 checksum recorded yet for '{triplet}' (version {version}).\n"
            f"Build locally instead via:\n"
            f"  python3 scripts/skia/build_skia.py --triplet {triplet}",
            file=sys.stderr,
        )
        return 1

    print(f"[skia-fetch] Downloading {url} ...")
    with tempfile.TemporaryDirectory(prefix="yacut_skia_fetch_") as tmp_dir:
        archive_path = Path(tmp_dir) / f"yacut-skia-{version}-{triplet}.tar.gz"
        try:
            with urllib.request.urlopen(url, timeout=120) as resp, archive_path.open("wb") as out_f:
                shutil.copyfileobj(resp, out_f)
        except urllib.error.URLError as exc:
            if not args.no_build_fallback:
                print(
                    f"[skia-fetch] Warning: Download failed ({exc}); building locally instead.",
                    file=sys.stderr,
                )
                return fallback_to_local_build(triplet, dest_root)
            print(
                f"ERROR: Failed to download {url}: {exc}\n"
                f"You can build locally instead with: python3 scripts/skia/build_skia.py --triplet {triplet}",
                file=sys.stderr,
            )
            return 1

        actual_sha256 = sha256_file(archive_path)
        if actual_sha256.lower() != expected_sha256.lower():
            print(
                f"ERROR: SHA-256 mismatch for {archive_path.name}!\n"
                f"  Expected: {expected_sha256}\n"
                f"  Actual  : {actual_sha256}",
                file=sys.stderr,
            )
            return 1

        if dest_root.exists():
            shutil.rmtree(dest_root)
        dest_root.mkdir(parents=True, exist_ok=True)
        with tarfile.open(archive_path, "r:gz") as tar:
            safe_extract_tar(tar, dest_root)

    if not expected_lib.is_file():
        print(f"ERROR: Extracted archive did not contain expected {expected_lib}", file=sys.stderr)
        return 1

    print(f"[skia-fetch] Verified and extracted Skia prebuilt to {dest_root}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
