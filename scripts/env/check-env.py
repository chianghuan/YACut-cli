#!/usr/bin/env python3
"""Cross-platform build environment preflight checker for YACut."""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import List, Optional, Sequence, Tuple

MIN_PYTHON = (3, 8)
MIN_CMAKE = (3, 25)
FFMPEG_MODULES = (
    ("libavformat", (59, 0)),
    ("libavcodec", (59, 0)),
    ("libavutil", (57, 0)),
    ("libswresample", (4, 0)),
)


@dataclass
class CheckResult:
    name: str
    required: bool
    status: str  # "OK", "WARN", "MISS"
    version: str
    details: str


def run_capture(
    cmd: Sequence[str], timeout: int = 10
) -> Tuple[int, str, str]:
    """Run a command and return (returncode, stdout, stderr)."""
    try:
        proc = subprocess.run(
            list(cmd),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            check=False,
        )
        return proc.returncode, proc.stdout.strip(), proc.stderr.strip()
    except (OSError, subprocess.SubprocessError) as exc:
        return -1, "", str(exc)


def parse_version(text: str) -> Optional[Tuple[int, ...]]:
    """Extract the first numeric dotted version tuple from text."""
    match = re.search(r"(\d+)\.(\d+)(?:\.(\d+))?", text)
    if not match:
        return None
    parts = [int(match.group(1)), int(match.group(2))]
    if match.group(3) is not None:
        parts.append(int(match.group(3)))
    return tuple(parts)


def version_gte(found: Optional[Tuple[int, ...]], minimum: Tuple[int, ...]) -> bool:
    """Return True if found version >= minimum version."""
    if found is None:
        return False
    length = max(len(found), len(minimum))
    padded_found = found + (0,) * (length - len(found))
    padded_min = minimum + (0,) * (length - len(minimum))
    return padded_found >= padded_min


def format_version(ver: Tuple[int, ...]) -> str:
    return ".".join(str(x) for x in ver)


def check_python() -> CheckResult:
    ver = sys.version_info[:3]
    ok = version_gte(ver, MIN_PYTHON)
    return CheckResult(
        name="Python",
        required=True,
        status="OK" if ok else "MISS",
        version=format_version(ver),
        details=sys.executable if ok else f"Need >= {format_version(MIN_PYTHON)}",
    )


def check_git() -> CheckResult:
    exe = shutil.which("git")
    if not exe:
        return CheckResult("Git", True, "MISS", "-", "git not found in PATH")
    rc, out, _ = run_capture([exe, "--version"])
    ver = parse_version(out)
    ver_str = format_version(ver) if ver else (out.splitlines()[0] if out else "unknown")
    return CheckResult(
        name="Git",
        required=True,
        status="OK" if rc == 0 else "MISS",
        version=ver_str,
        details=exe,
    )


def check_cmake() -> CheckResult:
    exe = shutil.which("cmake")
    if not exe:
        return CheckResult(
            "CMake", True, "MISS", "-", f"cmake >= {format_version(MIN_CMAKE)} not found"
        )
    rc, out, _ = run_capture([exe, "--version"])
    ver = parse_version(out)
    ok = rc == 0 and version_gte(ver, MIN_CMAKE)
    ver_str = format_version(ver) if ver else "unknown"
    details = exe if ok else f"Found {ver_str}, need >= {format_version(MIN_CMAKE)}"
    return CheckResult(
        name="CMake",
        required=True,
        status="OK" if ok else "MISS",
        version=ver_str,
        details=details,
    )


def check_ninja() -> CheckResult:
    exe = shutil.which("ninja")
    if not exe:
        return CheckResult("Ninja", True, "MISS", "-", "ninja not found in PATH")
    rc, out, _ = run_capture([exe, "--version"])
    ver_str = out.splitlines()[0] if out else "unknown"
    return CheckResult(
        name="Ninja",
        required=True,
        status="OK" if rc == 0 else "MISS",
        version=ver_str,
        details=exe,
    )


def check_cxx_compiler() -> Tuple[CheckResult, Optional[str]]:
    """Detect a C++20-capable compiler and return (CheckResult, compiler_path)."""
    candidates: List[str] = []
    env_cxx = os.environ.get("CXX")
    if env_cxx:
        candidates.append(env_cxx)
    if platform.system() == "Darwin":
        candidates.extend(["clang++", "g++"])
    elif platform.system() == "Windows":
        candidates.extend(["g++", "clang++", "cl"])
    else:
        candidates.extend(["g++", "clang++"])

    seen = set()
    for cand in candidates:
        exe = shutil.which(cand)
        if not exe or exe in seen:
            continue
        seen.add(exe)
        base = Path(exe).stem.lower()
        if base == "cl":
            rc, out, err = run_capture([exe])
            banner = (err or out).splitlines()[0] if (err or out) else ""
            ver = parse_version(banner)
            ok = ver is not None and version_gte(ver, (19, 29))
            return (
                CheckResult(
                    name="C++20 Compiler",
                    required=True,
                    status="OK" if ok else "WARN",
                    version=format_version(ver) if ver else "unknown",
                    details=f"MSVC ({exe})",
                ),
                exe,
            )

        rc, out, err = run_capture([exe, "--version"])
        first_line = (out or err).splitlines()[0] if (out or err) else ""
        ver = parse_version(first_line)
        is_apple_clang = "apple clang" in first_line.lower()
        is_clang = "clang" in first_line.lower() or "clang" in base
        min_ver = (13, 0) if is_apple_clang else ((12, 0) if is_clang else (10, 0))
        ok = rc == 0 and version_gte(ver, min_ver)
        ver_str = format_version(ver) if ver else "unknown"
        kind = "AppleClang" if is_apple_clang else ("Clang" if is_clang else "GCC")
        details = f"{kind} ({exe})"
        if not ok:
            details = f"{kind} {ver_str} < {format_version(min_ver)} ({exe})"
        return (
            CheckResult(
                name="C++20 Compiler",
                required=True,
                status="OK" if ok else "MISS",
                version=ver_str,
                details=details,
            ),
            exe,
        )

    return (
        CheckResult(
            name="C++20 Compiler",
            required=True,
            status="MISS",
            version="-",
            details="No g++, clang++, or cl found in PATH",
        ),
        None,
    )


def check_pkg_config() -> Tuple[CheckResult, Optional[str]]:
    exe = shutil.which("pkg-config") or shutil.which("pkgconf")
    if not exe:
        return (
            CheckResult(
                name="pkg-config",
                required=True,
                status="MISS",
                version="-",
                details="pkg-config not found in PATH",
            ),
            None,
        )
    rc, out, _ = run_capture([exe, "--version"])
    ver_str = out.splitlines()[0] if out else "unknown"
    return (
        CheckResult(
            name="pkg-config",
            required=True,
            status="OK" if rc == 0 else "MISS",
            version=ver_str,
            details=exe,
        ),
        exe,
    )


def detect_ffmpeg_license(pkg_config_exe: Optional[str]) -> CheckResult:
    """Detect whether FFmpeg was built with GPL/nonfree or LGPL."""
    ffmpeg_exe = shutil.which("ffmpeg")
    if ffmpeg_exe:
        rc, out, err = run_capture([ffmpeg_exe, "-buildconf"])
        combined = f"{out}\n{err}"
        if rc == 0 and combined.strip():
            has_gpl = "--enable-gpl" in combined
            has_nonfree = "--enable-nonfree" in combined
            has_v3 = "--enable-version3" in combined
            if has_nonfree:
                lic = "nonfree"
                details = "ffmpeg -buildconf reports --enable-nonfree (not redistributable)"
            elif has_gpl:
                lic = "GPLv3" if has_v3 else "GPLv2+"
                details = "ffmpeg -buildconf reports --enable-gpl (AGPL/GPL builds only)"
            else:
                lic = "LGPLv3" if has_v3 else "LGPLv2.1+"
                details = "ffmpeg -buildconf reports LGPL (commercial-safe)"
            return CheckResult(
                name="FFmpeg License",
                required=False,
                status="OK",
                version=lic,
                details=details,
            )

    if pkg_config_exe:
        rc, out, _ = run_capture([pkg_config_exe, "--variable=license", "libavcodec"])
        if rc == 0 and out:
            return CheckResult(
                name="FFmpeg License",
                required=False,
                status="OK",
                version=out,
                details="Detected via pkg-config libavcodec",
            )

    return CheckResult(
        name="FFmpeg License",
        required=False,
        status="WARN",
        version="unknown",
        details="ffmpeg binary not found; could not inspect -buildconf",
    )


def check_ffmpeg(pkg_config_exe: Optional[str]) -> List[CheckResult]:
    results: List[CheckResult] = []
    if not pkg_config_exe:
        results.append(
            CheckResult(
                name="FFmpeg (libav*)",
                required=True,
                status="MISS",
                version="-",
                details="Cannot probe FFmpeg without pkg-config",
            )
        )
        return results

    missing: List[str] = []
    versions: List[str] = []
    for mod, min_ver in FFMPEG_MODULES:
        rc, out, _ = run_capture([pkg_config_exe, "--modversion", mod])
        ver = parse_version(out) if rc == 0 else None
        if rc != 0 or not version_gte(ver, min_ver):
            found = format_version(ver) if ver else "missing"
            missing.append(f"{mod}({found}<{format_version(min_ver)})")
        else:
            short_name = mod.replace("lib", "")
            versions.append(f"{short_name}={format_version(ver)}")

    if missing:
        results.append(
            CheckResult(
                name="FFmpeg (libav*)",
                required=True,
                status="MISS",
                version="-",
                details="Missing/outdated: " + ", ".join(missing),
            )
        )
    else:
        results.append(
            CheckResult(
                name="FFmpeg (libav*)",
                required=True,
                status="OK",
                version=versions[0].split("=")[1] if versions else "ok",
                details=", ".join(versions),
            )
        )

    results.append(detect_ffmpeg_license(pkg_config_exe))
    return results


def _candidate_prefixes(compiler_exe: Optional[str]) -> List[Path]:
    prefixes: List[Path] = []
    if compiler_exe:
        # e.g. C:\msys64\ucrt64\bin\g++.exe -> C:\msys64\ucrt64
        prefixes.append(Path(compiler_exe).resolve().parent.parent)
    for env_var in ("CMAKE_PREFIX_PATH", "VCPKG_ROOT", "HOMEBREW_PREFIX"):
        val = os.environ.get(env_var)
        if val:
            for item in val.split(os.pathsep):
                if item:
                    prefixes.append(Path(item))
    for std_dir in ("/opt/homebrew", "/usr/local", "/usr", "C:/msys64/ucrt64"):
        p = Path(std_dir)
        if p.exists():
            prefixes.append(p)
    unique: List[Path] = []
    seen = set()
    for p in prefixes:
        key = str(p)
        if key not in seen:
            seen.add(key)
            unique.append(p)
    return unique


def check_ocio(
    pkg_config_exe: Optional[str], compiler_exe: Optional[str]
) -> CheckResult:
    if pkg_config_exe:
        for mod in ("OpenColorIO", "opencolorio"):
            rc, out, _ = run_capture([pkg_config_exe, "--modversion", mod])
            if rc == 0 and out:
                return CheckResult(
                    name="OpenColorIO",
                    required=False,
                    status="OK",
                    version=out.splitlines()[0],
                    details=f"Found via pkg-config ({mod})",
                )

    for prefix in _candidate_prefixes(compiler_exe):
        for rel in (
            "lib/cmake/OpenColorIO/OpenColorIOConfig.cmake",
            "lib64/cmake/OpenColorIO/OpenColorIOConfig.cmake",
            "share/cmake/OpenColorIO/OpenColorIOConfig.cmake",
        ):
            cfg = prefix / rel
            if cfg.is_file():
                return CheckResult(
                    name="OpenColorIO",
                    required=False,
                    status="OK",
                    version="cmake",
                    details=str(cfg),
                )

    return CheckResult(
        name="OpenColorIO",
        required=False,
        status="WARN",
        version="-",
        details="Optional: not found (build with -DYACUT_ENABLE_OCIO=OFF if unavailable)",
    )


def _find_glslang_validator(vulkan_sdk: Optional[str]) -> Optional[str]:
    exe = shutil.which("glslangValidator")
    if exe:
        return exe
    if vulkan_sdk:
        exe_name = (
            "glslangValidator.exe"
            if platform.system() == "Windows"
            else "glslangValidator"
        )
        candidate = Path(vulkan_sdk) / "bin" / exe_name
        if candidate.is_file():
            return str(candidate)
    return None


def check_vulkan(
    pkg_config_exe: Optional[str], compiler_exe: Optional[str]
) -> CheckResult:
    vulkan_sdk = os.environ.get("VULKAN_SDK")
    hdr_version: Optional[str] = None
    hdr_details: Optional[str] = None

    if vulkan_sdk:
        hdr = Path(vulkan_sdk) / "include" / "vulkan" / "vulkan.h"
        if hdr.is_file():
            ver = parse_version(vulkan_sdk)
            hdr_version = format_version(ver) if ver else "SDK"
            hdr_details = f"VULKAN_SDK={vulkan_sdk}"

    if hdr_details is None and pkg_config_exe:
        rc, out, _ = run_capture([pkg_config_exe, "--modversion", "vulkan"])
        if rc == 0 and out:
            hdr_version = out.splitlines()[0]
            hdr_details = "Found via pkg-config (vulkan)"

    if hdr_details is None:
        for prefix in _candidate_prefixes(compiler_exe):
            hdr = prefix / "include" / "vulkan" / "vulkan.h"
            if hdr.is_file():
                hdr_version = "headers"
                hdr_details = str(hdr)
                break

    if hdr_details is not None:
        glslang_exe = _find_glslang_validator(vulkan_sdk)
        if glslang_exe:
            return CheckResult(
                name="Vulkan Headers/SDK",
                required=False,
                status="OK",
                version=hdr_version or "headers",
                details=f"{hdr_details}; glslangValidator={glslang_exe}",
            )
        return CheckResult(
            name="Vulkan Headers/SDK",
            required=False,
            status="WARN",
            version=hdr_version or "headers",
            details=(
                f"{hdr_details}; MISSING glslangValidator "
                "(install glslang-tools / glslang / mingw-w64-ucrt-x86_64-glslang)"
            ),
        )

    note = (
        "Optional on macOS (uses Metal)"
        if platform.system() == "Darwin"
        else "Optional: Vulkan headers not found (GPU Vulkan backend disabled)"
    )
    return CheckResult(
        name="Vulkan Headers/SDK",
        required=False,
        status="WARN",
        version="-",
        details=note,
    )


def print_table(results: Sequence[CheckResult]) -> None:
    os_info = f"{platform.system()} {platform.release()} ({platform.machine()})"
    print(f"YACut Environment Check - {os_info}")
    headers = ("Component", "Req", "Status", "Version", "Details")
    rows = [
        (
            r.name,
            "yes" if r.required else "no",
            r.status,
            r.version,
            r.details,
        )
        for r in results
    ]
    widths = [len(h) for h in headers]
    for row in rows:
        for idx, cell in enumerate(row):
            widths[idx] = max(widths[idx], len(cell))

    sep = "+-" + "-+-".join("-" * w for w in widths) + "-+"
    fmt = "| " + " | ".join(f"{{:<{w}}}" for w in widths) + " |"

    print(sep)
    print(fmt.format(*headers))
    print(sep)
    for row in rows:
        print(fmt.format(*row))
    print(sep)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify YACut build toolchain and library dependencies."
    )
    parser.add_argument(
        "--json",
        action="store_true",
        dest="as_json",
        help="Output machine-readable JSON report.",
    )
    args = parser.parse_args(argv)

    results: List[CheckResult] = []
    results.append(check_python())
    results.append(check_git())
    results.append(check_cmake())
    results.append(check_ninja())

    cxx_res, compiler_exe = check_cxx_compiler()
    results.append(cxx_res)

    pkg_res, pkg_exe = check_pkg_config()
    results.append(pkg_res)

    results.extend(check_ffmpeg(pkg_exe))
    results.append(check_ocio(pkg_exe, compiler_exe))
    results.append(check_vulkan(pkg_exe, compiler_exe))

    failed = [r for r in results if r.required and r.status != "OK"]
    ok = len(failed) == 0

    if args.as_json:
        payload = {
            "ok": ok,
            "platform": {
                "system": platform.system(),
                "release": platform.release(),
                "machine": platform.machine(),
            },
            "checks": [asdict(r) for r in results],
        }
        print(json.dumps(payload, indent=2))
    else:
        print_table(results)
        if ok:
            print("Result: PASS (all required build dependencies are available).")
        else:
            names = ", ".join(r.name for r in failed)
            print(f"Result: FAIL (missing required dependencies: {names}).")

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
