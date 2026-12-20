#!/usr/bin/env python3
"""Unified local & CI release gate for YACut.

Runs every required quality & delivery check in sequence and fails fast on any
regression:
  1. Preflight environment check (`scripts/env/check-env.py`)
  2. Build (`-Werror`) + full CTest (unit tests, smoke tests, 6 fuzz corpus suites)
  3. Standalone bundle (`scripts/package/bundle.py`, stripped by default)
  4. License compliance gate (`scripts/build/verify-license.py`)
  5. Stripped-PATH CLI smoke test (`scripts/deploy/smoke-test-dist.py`)
  6. External C++20 SDK consumer smoke test (`scripts/deploy/smoke-test-sdk.py`)
  7. Release archive + SHA256SUMS (`scripts/package/package-release.py`)
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


def _step(title: str, cmd: list[str]) -> None:
    print("")
    print(f"=== [release-gate] {title} ===")
    print("[release-gate] $", " ".join(cmd))
    subprocess.run(cmd, check=True, cwd=str(REPO_ROOT))


def main() -> int:
    parser = argparse.ArgumentParser(description="Run full YACut test & release gate.")
    parser.add_argument(
        "--build-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "build" / "host",
        help="CMake build directory (default: build/host).",
    )
    parser.add_argument(
        "--dist-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "build" / "dist",
        help="Bundle output directory (default: build/dist).",
    )
    parser.add_argument(
        "--release-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "build" / "release",
        help="Release archive output directory (default: build/release).",
    )
    parser.add_argument(
        "--flavor",
        choices=("agpl", "commercial"),
        default="agpl",
        help="License flavor to validate (default: agpl).",
    )
    parser.add_argument("--jobs", type=int, default=16, help="Parallel build jobs.")
    parser.add_argument("--skip-package", action="store_true", help="Skip final zip/tar.gz archive.")
    args = parser.parse_args()

    py = sys.executable
    build_dir = args.build_dir.resolve()
    dist_dir = args.dist_dir.resolve()
    release_dir = args.release_dir.resolve()

    _step("1/7 Environment preflight", [py, "scripts/env/check-env.py"])
    _step(
        "2/7 Build (-Werror) & CTest (unit + smoke + fuzz corpus)",
        [
            "cmake",
            "--build",
            str(build_dir),
            "-j",
            str(args.jobs),
        ],
    )
    _step(
        "2b/7 CTest full suite",
        ["ctest", "--test-dir", str(build_dir), "--output-on-failure", "-j", "4"],
    )
    _step(
        "3/7 Bundle standalone runtime + SDK",
        [
            py,
            "scripts/package/bundle.py",
            "--build-dir",
            str(build_dir),
            "--output-dir",
            str(dist_dir),
            "--flavor",
            args.flavor,
        ],
    )
    _step(
        "4/7 License compliance gate",
        [
            py,
            "scripts/build/verify-license.py",
            "--target",
            str(dist_dir),
            "--flavor",
            args.flavor,
        ],
    )
    _step(
        "5/7 Stripped-PATH CLI smoke test",
        [py, "scripts/deploy/smoke-test-dist.py", "--dist-dir", str(dist_dir)],
    )
    _step(
        "6/7 External C++20 SDK consumer smoke test",
        [py, "scripts/deploy/smoke-test-sdk.py", "--sdk-dir", str(dist_dir)],
    )
    if not args.skip_package:
        _step(
            "7/7 Package release archive + SHA256SUMS",
            [
                py,
                "scripts/package/package-release.py",
                "--dist-dir",
                str(dist_dir),
                "--out-dir",
                str(release_dir),
                "--flavor",
                args.flavor,
            ],
        )

    print("")
    print("=== [release-gate] ALL GATES PASSED ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
