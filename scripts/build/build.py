#!/usr/bin/env python3
"""Unified cross-platform CMake configure, build, and test driver for YACut."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
PRESETS_FILE = REPO_ROOT / "CMakePresets.json"


def load_presets_json() -> Dict[str, Any]:
    if not PRESETS_FILE.is_file():
        return {}
    with PRESETS_FILE.open("r", encoding="utf-8") as fh:
        return json.load(fh)


def _merge_configure_preset(
    name: str, by_name: Dict[str, Dict[str, Any]], visited: Optional[set] = None
) -> Dict[str, Any]:
    if visited is None:
        visited = set()
    if name in visited or name not in by_name:
        return {}
    visited.add(name)
    preset = by_name[name]
    merged: Dict[str, Any] = {}
    inherits = preset.get("inherits", [])
    if isinstance(inherits, str):
        inherits = [inherits]
    for parent in inherits:
        parent_cfg = _merge_configure_preset(parent, by_name, visited)
        merged.update(parent_cfg)
    merged.update(preset)
    return merged


def resolve_preset_info(
    preset_name: str,
) -> Tuple[Optional[Path], bool, bool]:
    """Return (binary_dir, has_build_preset, has_test_preset) for a preset."""
    data = load_presets_json()
    configure_presets = {
        p["name"]: p for p in data.get("configurePresets", []) if "name" in p
    }
    build_presets = {
        p["name"]: p for p in data.get("buildPresets", []) if "name" in p
    }
    test_presets = {
        p["name"]: p for p in data.get("testPresets", []) if "name" in p
    }

    has_build = preset_name in build_presets
    has_test = preset_name in test_presets

    cfg_name = preset_name
    if has_build and "configurePreset" in build_presets[preset_name]:
        cfg_name = build_presets[preset_name]["configurePreset"]

    binary_dir: Optional[Path] = None
    if cfg_name in configure_presets:
        merged = _merge_configure_preset(cfg_name, configure_presets)
        raw_dir = merged.get("binaryDir")
        if isinstance(raw_dir, str) and raw_dir:
            expanded = (
                raw_dir.replace("${sourceDir}", str(REPO_ROOT))
                .replace("${presetName}", cfg_name)
                .replace("${sourceParentDir}", str(REPO_ROOT.parent))
                .replace("${sourceDirName}", REPO_ROOT.name)
            )
            p = Path(expanded)
            binary_dir = p if p.is_absolute() else (REPO_ROOT / p)

    return binary_dir, has_build, has_test


def run_step(cmd: Sequence[str], dry_run: bool) -> int:
    pretty = " ".join(
        f'"{arg}"' if (" " in arg and not arg.startswith('"')) else arg
        for arg in cmd
    )
    prefix = "[dry-run]" if dry_run else "[run]"
    print(f"{prefix} {pretty}", flush=True)
    if dry_run:
        return 0
    proc = subprocess.run(list(cmd), cwd=str(REPO_ROOT), check=False)
    return proc.returncode


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Unified cross-platform build and test driver for YACut."
    )
    mode_group = parser.add_mutually_exclusive_group()
    mode_group.add_argument(
        "--preset",
        help="CMake preset name (e.g. dev, release-agpl, release-commercial).",
    )
    mode_group.add_argument(
        "--build-dir",
        help="Explicit CMake build directory (alternative to --preset).",
    )
    parser.add_argument(
        "--config",
        choices=("Debug", "Release", "RelWithDebInfo", "MinSizeRel"),
        help="Build configuration (for --build-dir or multi-config generators).",
    )
    parser.add_argument(
        "--clean",
        action="store_true",
        help="Remove the build directory before configuring.",
    )
    parser.add_argument(
        "--skip-tests",
        action="store_true",
        help="Skip running ctest after building.",
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=max(1, os.cpu_count() or 1),
        help="Number of parallel build/test jobs (default: CPU count).",
    )
    parser.add_argument(
        "--target",
        action="append",
        default=[],
        help="Optional CMake target(s) to build.",
    )
    parser.add_argument(
        "--cmake-arg",
        action="append",
        default=[],
        help="Extra argument(s) passed to cmake configure (e.g. -DYACUT_ENABLE_OCIO=OFF).",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print commands without executing them.",
    )
    args = parser.parse_args(argv)

    if args.jobs < 1:
        print("ERROR: --jobs must be >= 1", file=sys.stderr)
        return 2

    cmake_exe = shutil.which("cmake") or "cmake"
    ctest_exe = shutil.which("ctest") or "ctest"

    preset = args.preset
    build_dir: Optional[Path] = None
    has_build_preset = False
    has_test_preset = False

    if not preset and not args.build_dir:
        if PRESETS_FILE.is_file():
            preset = "dev"
        else:
            args.build_dir = "build/host"

    if preset:
        if not PRESETS_FILE.is_file():
            print(
                f"ERROR: --preset '{preset}' requested, but {PRESETS_FILE} was not found.",
                file=sys.stderr,
            )
            return 1
        build_dir, has_build_preset, has_test_preset = resolve_preset_info(preset)
        if build_dir is None:
            print(
                f"ERROR: Could not resolve binaryDir for preset '{preset}' in {PRESETS_FILE}.",
                file=sys.stderr,
            )
            return 1
    else:
        raw_bd = Path(args.build_dir)
        build_dir = raw_bd if raw_bd.is_absolute() else (REPO_ROOT / raw_bd)

    if args.clean:
        if args.dry_run:
            print(f"[dry-run] remove directory {build_dir}")
        elif build_dir.exists():
            print(f"[clean] Removing {build_dir}", flush=True)
            shutil.rmtree(build_dir)

    # 1. Configure
    if preset:
        configure_cmd: List[str] = [cmake_exe, "--preset", preset]
        if args.cmake_arg:
            configure_cmd.extend(args.cmake_arg)
    else:
        configure_cmd = [cmake_exe, "-S", str(REPO_ROOT), "-B", str(build_dir)]
        if shutil.which("ninja"):
            configure_cmd.extend(["-G", "Ninja"])
        if args.config:
            configure_cmd.append(f"-DCMAKE_BUILD_TYPE={args.config}")
        if args.cmake_arg:
            configure_cmd.extend(args.cmake_arg)

    rc = run_step(configure_cmd, args.dry_run)
    if rc != 0:
        return rc

    # 2. Build
    if preset and has_build_preset:
        build_cmd: List[str] = [
            cmake_exe,
            "--build",
            "--preset",
            preset,
            "--parallel",
            str(args.jobs),
        ]
    else:
        build_cmd = [
            cmake_exe,
            "--build",
            str(build_dir),
            "--parallel",
            str(args.jobs),
        ]
    if args.config:
        build_cmd.extend(["--config", args.config])
    if args.target:
        build_cmd.append("--target")
        build_cmd.extend(args.target)

    rc = run_step(build_cmd, args.dry_run)
    if rc != 0:
        return rc

    # 3. Test
    if not args.skip_tests:
        if preset and has_test_preset:
            test_cmd: List[str] = [
                ctest_exe,
                "--preset",
                preset,
                "--output-on-failure",
                "--parallel",
                str(args.jobs),
            ]
        else:
            test_cmd = [
                ctest_exe,
                "--test-dir",
                str(build_dir),
                "--output-on-failure",
                "--parallel",
                str(args.jobs),
            ]
        if args.config:
            test_cmd.extend(["-C", args.config])

        rc = run_step(test_cmd, args.dry_run)
        if rc != 0:
            return rc

    return 0


if __name__ == "__main__":
    sys.exit(main())
