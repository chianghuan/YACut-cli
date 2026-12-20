#!/usr/bin/env python3
"""Clean-PATH standalone smoke test for a bundled YACut.CLI distribution.

Executes <dist-dir>/bin/yacut(.exe) under a strictly stripped environment
(no MSYS2/MinGW/Homebrew/vcpkg in PATH, no LD_LIBRARY_PATH/DYLD_LIBRARY_PATH)
to verify true standalone portability.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import platform
import subprocess
import sys
import tempfile
from typing import Dict, List, Optional, Tuple


DEFAULT_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


def _build_clean_env() -> Dict[str, str]:
    """Construct a minimal OS-only environment with zero developer toolchains in PATH."""
    system = platform.system()
    env: Dict[str, str] = {}

    if system == "Windows":
        sys_root = os.environ.get("SystemRoot") or os.environ.get("WINDIR") or r"C:\Windows"
        keep_keys = (
            "SystemRoot",
            "SYSTEMDRIVE",
            "WINDIR",
            "TEMP",
            "TMP",
            "COMSPEC",
            "PATHEXT",
            "USERNAME",
            "USERPROFILE",
            "LOCALAPPDATA",
            "APPDATA",
            "PROGRAMDATA",
            "NUMBER_OF_PROCESSORS",
            "PROCESSOR_ARCHITECTURE",
        )
        for key in keep_keys:
            val = os.environ.get(key)
            if val is not None:
                env[key] = val
        env.setdefault("SystemRoot", sys_root)
        env.setdefault("WINDIR", sys_root)
        env["PATH"] = f"{sys_root}\\System32;{sys_root}"
    else:
        keep_keys = ("HOME", "TMPDIR", "USER", "LANG", "LC_ALL", "TERM")
        for key in keep_keys:
            val = os.environ.get(key)
            if val is not None:
                env[key] = val
        env["PATH"] = "/usr/bin:/bin"
        # Intentionally omit LD_LIBRARY_PATH, DYLD_LIBRARY_PATH, DYLD_FALLBACK_LIBRARY_PATH

    return env


def _run_yacut(
    exe_path: pathlib.Path,
    args: List[str],
    env: Dict[str, str],
    cwd: pathlib.Path,
    timeout: int = 120,
) -> Tuple[int, str, str]:
    proc = subprocess.run(
        [str(exe_path), *args],
        cwd=str(cwd),
        env=env,
        text=True,
        encoding="utf-8",
        errors="replace",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout, proc.stderr


def _parse_json_output(stdout: str) -> Optional[object]:
    text = stdout.strip()
    if not text:
        return None
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        # Some commands may print progress lines before the final JSON line.
        for line in reversed(text.splitlines()):
            line = line.strip()
            if line.startswith("{") and line.endswith("}"):
                try:
                    return json.loads(line)
                except json.JSONDecodeError:
                    continue
        return None


def _draft_assets_exist(draft_path: pathlib.Path) -> bool:
    try:
        data = json.loads(draft_path.read_text(encoding="utf-8"))
    except Exception:
        return False
    assets = data.get("assets")
    if not isinstance(assets, dict) or not assets:
        return False
    for asset_val in assets.values():
        rel_path: Optional[str] = None
        if isinstance(asset_val, str):
            rel_path = asset_val
        elif isinstance(asset_val, dict):
            p = asset_val.get("path")
            if isinstance(p, str):
                rel_path = p
        if not rel_path:
            return False
        resolved = (draft_path.parent / rel_path).resolve()
        if not resolved.is_file():
            return False
    return True


def _pick_export_draft(drafts_dir: pathlib.Path) -> Optional[pathlib.Path]:
    if not drafts_dir.is_dir():
        return None
    # Prefer 01-*.json first, then any other valid non-negative draft (skip 98/99 error fixtures).
    candidates = sorted(drafts_dir.glob("01-*.json")) + sorted(
        p for p in drafts_dir.glob("*.json")
        if not p.name.startswith(("01-", "98-", "99-"))
    )
    for draft in candidates:
        if _draft_assets_exist(draft):
            return draft
    return None


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Run stripped-PATH smoke tests against a bundled YACut.CLI dist directory."
    )
    parser.add_argument(
        "--dist-dir",
        type=pathlib.Path,
        required=True,
        help="Path to bundled dist directory (containing bin/yacut(.exe)).",
    )
    parser.add_argument(
        "--repo-root",
        type=pathlib.Path,
        default=DEFAULT_REPO_ROOT,
        help="Path to repository root for locating tests/data fixtures (default: auto-detected).",
    )
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    dist_dir = args.dist_dir.resolve()
    repo_root = args.repo_root.resolve()

    exe_name = "yacut.exe" if platform.system() == "Windows" else "yacut"
    exe_path = dist_dir / "bin" / exe_name
    if not exe_path.is_file():
        print(f"[smoke] FAIL: executable not found at {exe_path}", file=sys.stderr)
        return 1

    clean_env = _build_clean_env()
    print(f"[smoke] Binary : {exe_path}")
    print(f"[smoke] PATH   : {clean_env['PATH']}")

    passed = 0
    skipped = 0
    failed = 0

    def run_case(
        name: str,
        cli_args: List[str],
        cwd: pathlib.Path,
        expect_json: bool = True,
        expect_file: Optional[pathlib.Path] = None,
    ) -> None:
        nonlocal passed, failed
        rc, out, err = _run_yacut(exe_path, cli_args, clean_env, cwd=cwd)
        if rc != 0:
            failed += 1
            print(f"[smoke] FAIL {name} (exit={rc})")
            if out.strip():
                print(f"  stdout: {out.strip()[:400]}")
            if err.strip():
                print(f"  stderr: {err.strip()[:400]}")
            return

        if expect_json:
            parsed = _parse_json_output(out)
            if parsed is None:
                failed += 1
                print(f"[smoke] FAIL {name} (invalid JSON stdout)")
                print(f"  stdout: {out.strip()[:400]}")
                return

        if expect_file is not None:
            if not expect_file.is_file() or expect_file.stat().st_size == 0:
                failed += 1
                print(f"[smoke] FAIL {name} (expected non-empty output file {expect_file})")
                return

        passed += 1
        extra = f" -> {expect_file.name} ({expect_file.stat().st_size} bytes)" if expect_file else ""
        print(f"[smoke] PASS {name}{extra}")

    with tempfile.TemporaryDirectory(prefix="yacut-smoke-") as tmp_str:
        tmp_dir = pathlib.Path(tmp_str)

        # 1. --version --json
        run_case("version", ["--version", "--json"], cwd=tmp_dir, expect_json=True)

        # 2. doctor --json
        run_case("doctor", ["doctor", "--json"], cwd=tmp_dir, expect_json=True)

        # 3. presets --json
        run_case("presets", ["presets", "--json"], cwd=tmp_dir, expect_json=True)

        sample_video = repo_root / "tests" / "data" / "media-720p" / "BigBuckBunny-720p.mp4"
        sample_draft = (
            repo_root / "tests" / "data" / "drafts" / "14-preview-phase-b-transform-rotation-720p.json"
        )

        # 4. probe
        if sample_video.is_file():
            run_case("probe", ["probe", str(sample_video), "--json"], cwd=tmp_dir, expect_json=True)
        else:
            skipped += 1
            print(f"[smoke] SKIP probe (sample missing: {sample_video})")

        # 5. validate
        if sample_draft.is_file() and _draft_assets_exist(sample_draft):
            run_case("validate", ["validate", str(sample_draft), "--json"], cwd=tmp_dir, expect_json=True)
        else:
            skipped += 1
            print(f"[smoke] SKIP validate (draft or assets missing: {sample_draft})")

        # 6. inspect-video
        if sample_video.is_file():
            frame_out = tmp_dir / "frame.png"
            run_case(
                "inspect-video",
                ["inspect-video", str(sample_video), "--at", "500", "-o", str(frame_out), "--json"],
                cwd=tmp_dir,
                expect_json=True,
                expect_file=frame_out,
            )
        else:
            skipped += 1
            print(f"[smoke] SKIP inspect-video (sample missing: {sample_video})")

        # 7. export --in 0 --out 500 --cpu
        export_draft = _pick_export_draft(repo_root / "tests" / "data" / "drafts")
        if export_draft is not None:
            video_out = tmp_dir / "out.mp4"
            run_case(
                f"export ({export_draft.name})",
                [
                    "export",
                    str(export_draft),
                    "-o",
                    str(video_out),
                    "--in",
                    "0",
                    "--out",
                    "500",
                    "--cpu",
                    "--json",
                ],
                cwd=tmp_dir,
                expect_json=True,
                expect_file=video_out,
            )
        else:
            skipped += 1
            print("[smoke] SKIP export (no draft with available test media found)")

    print("")
    print(f"=== Smoke Test Summary: {passed} passed, {skipped} skipped, {failed} failed ===")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
