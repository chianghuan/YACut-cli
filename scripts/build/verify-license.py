#!/usr/bin/env python3
"""Verify license compliance of YACut binaries and distribution bundles."""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple

# Libraries prohibited in commercial (closed-source / LGPL-only) distributions.
DEFAULT_FORBIDDEN_PATTERNS: Tuple[Tuple[str, str], ...] = (
    ("x264", r"(?:^|[^a-z0-9])(?:lib)?x264(?:[^a-z0-9]|$)"),
    ("x265", r"(?:^|[^a-z0-9])(?:lib)?x265(?:[^a-z0-9]|$)"),
    ("xvid", r"(?:^|[^a-z0-9])(?:lib)?xvid(?:core)?(?:[^a-z0-9]|$)"),
    ("postproc", r"(?:^|[^a-z0-9])(?:lib)?postproc(?:[^a-z0-9]|$)"),
    ("libgpl", r"libgpl"),
    ("avisynth", r"avisynth"),
    ("frei0r", r"frei0r"),
    ("vidstab", r"vidstab"),
    ("fdk-aac", r"(?:lib)?fdk[-_]?aac"),
    ("faac", r"(?:^|[^a-z0-9])(?:lib)?faac(?:[^a-z0-9]|$)"),
    # Text/shaping stack LGPL/GPL leak guards (commercial builds must use vendored libs).
    ("graphite2", r"(?:^|[^a-z0-9])(?:lib)?graphite2(?:[^a-z0-9]|$)"),
    ("fribidi", r"(?:^|[^a-z0-9])(?:lib)?fribidi(?:[^a-z0-9]|$)"),
    ("glib-2.0", r"(?:^|[^a-z0-9])(?:lib)?glib[-_]?2(?:\.0)?(?:[^a-z0-9]|$)"),
    ("gobject-2.0", r"(?:^|[^a-z0-9])(?:lib)?gobject[-_]?2(?:\.0)?(?:[^a-z0-9]|$)"),
    ("pango", r"(?:^|[^a-z0-9])(?:lib)?pango(?:ft2|cairo|win32)?(?:[-_]1(?:\.0)?)?(?:[^a-z0-9]|$)"),
    ("cairo", r"(?:^|[^a-z0-9])(?:lib)?cairo(?:[-_]gobject)?(?:[^a-z0-9]|$)"),
)

SHARED_LIB_SUFFIXES = (".dll", ".dylib", ".so")


def run_capture(cmd: Sequence[str], timeout: int = 15) -> Tuple[int, str, str]:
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
        return proc.returncode, proc.stdout, proc.stderr
    except (OSError, subprocess.SubprocessError) as exc:
        return -1, "", str(exc)


def read_magic(path: Path) -> bytes:
    try:
        with path.open("rb") as fh:
            return fh.read(4)
    except OSError:
        return b""


def is_shared_lib_filename(name: str) -> bool:
    lower = name.lower()
    if lower.endswith(".dll") or lower.endswith(".dylib") or lower.endswith(".so"):
        return True
    return ".so." in lower


def detect_binary_kind(path: Path) -> Optional[str]:
    """Return 'pe', 'elf', 'macho', or None."""
    magic = read_magic(path)
    if magic.startswith(b"MZ"):
        return "pe"
    if magic == b"\x7fELF":
        return "elf"
    if magic in (
        b"\xfe\xed\xfa\xce",
        b"\xce\xfa\xed\xfe",
        b"\xfe\xed\xfa\xcf",
        b"\xcf\xfa\xed\xfe",
        b"\xca\xfe\xba\xbe",
        b"\xbe\xba\xfe\xca",
    ):
        return "macho"
    return None


def inspect_pe_imports(path: Path) -> Tuple[List[str], Optional[str]]:
    objdump = shutil.which("objdump")
    if objdump:
        rc, out, err = run_capture([objdump, "-p", str(path)])
        if rc == 0:
            imports: List[str] = []
            for line in out.splitlines():
                match = re.search(r"DLL Name:\s*(\S+)", line)
                if match:
                    imports.append(match.group(1))
            return imports, None
        return [], f"objdump failed on {path.name}: {err.strip()}"

    dumpbin = shutil.which("dumpbin")
    if dumpbin:
        rc, out, err = run_capture([dumpbin, "/dependents", str(path)])
        if rc == 0:
            imports = []
            for line in out.splitlines():
                stripped = line.strip()
                if stripped.lower().endswith(".dll"):
                    imports.append(stripped)
            return imports, None
        return [], f"dumpbin failed on {path.name}: {err.strip()}"

    return [], "Neither objdump nor dumpbin found in PATH"


def inspect_elf_imports(path: Path) -> Tuple[List[str], Optional[str]]:
    ldd = shutil.which("ldd")
    if ldd:
        rc, out, err = run_capture([ldd, str(path)])
        if rc == 0:
            imports: List[str] = []
            for line in out.splitlines():
                stripped = line.strip()
                if not stripped or "statically linked" in stripped:
                    continue
                if "=>" in stripped:
                    left = stripped.split("=>", 1)[0].strip()
                    if left:
                        imports.append(os.path.basename(left))
                else:
                    token = stripped.split()[0]
                    if ".so" in token:
                        imports.append(os.path.basename(token))
            return imports, None

    readelf = shutil.which("readelf")
    if readelf:
        rc, out, err = run_capture([readelf, "-d", str(path)])
        if rc == 0:
            imports = []
            for line in out.splitlines():
                match = re.search(r"\(NEEDED\).*\[([^\]]+)\]", line)
                if match:
                    imports.append(os.path.basename(match.group(1)))
            return imports, None
        return [], f"readelf failed on {path.name}: {err.strip()}"

    return [], "Neither ldd nor readelf found in PATH"


def inspect_macho_imports(path: Path) -> Tuple[List[str], Optional[str]]:
    otool = shutil.which("otool")
    if not otool:
        return [], "otool not found in PATH"
    rc, out, err = run_capture([otool, "-L", str(path)])
    if rc != 0:
        return [], f"otool -L failed on {path.name}: {err.strip()}"
    imports: List[str] = []
    lines = out.splitlines()
    for line in lines[1:]:
        stripped = line.strip()
        if not stripped:
            continue
        lib_path = stripped.split(" (", 1)[0].strip()
        if lib_path:
            imports.append(os.path.basename(lib_path))
    return imports, None


def inspect_binary(path: Path) -> Tuple[List[str], Optional[str]]:
    kind = detect_binary_kind(path)
    if kind == "pe":
        return inspect_pe_imports(path)
    if kind == "elf":
        return inspect_elf_imports(path)
    if kind == "macho":
        return inspect_macho_imports(path)
    return [], None


def collect_targets(target: Path) -> Tuple[List[Path], List[Path]]:
    """Return (binaries_to_inspect, shared_lib_files_in_dir)."""
    binaries: List[Path] = []
    shared_libs: List[Path] = []
    if target.is_file():
        if detect_binary_kind(target) is not None:
            binaries.append(target)
        if is_shared_lib_filename(target.name):
            shared_libs.append(target)
        return binaries, shared_libs

    for root, _, files in os.walk(target):
        for fname in sorted(files):
            fpath = Path(root) / fname
            if fpath.is_symlink():
                if is_shared_lib_filename(fname):
                    shared_libs.append(fpath)
                continue
            if is_shared_lib_filename(fname):
                shared_libs.append(fpath)
            if detect_binary_kind(fpath) is not None:
                binaries.append(fpath)
    return binaries, shared_libs


def match_forbidden(
    lib_name: str, patterns: Sequence[Tuple[str, re.Pattern[str]]]
) -> Optional[str]:
    lower = os.path.basename(lib_name).lower()
    for label, regex in patterns:
        if regex.search(lower):
            return label
    return None


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify dynamic library dependencies against YACut license flavor."
    )
    parser.add_argument(
        "--target",
        required=True,
        help="Path to executable, shared library, or distribution directory.",
    )
    parser.add_argument(
        "--flavor",
        required=True,
        choices=("commercial", "agpl"),
        help="License flavor to validate against.",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        dest="as_json",
        help="Output machine-readable JSON report.",
    )
    parser.add_argument(
        "--extra-forbidden",
        action="append",
        default=[],
        help="Additional regex pattern(s) treated as forbidden in commercial mode.",
    )
    args = parser.parse_args(argv)

    target = Path(args.target).resolve()
    if not target.exists():
        msg = f"Target path does not exist: {target}"
        if args.as_json:
            print(json.dumps({"ok": False, "error": msg}, indent=2))
        else:
            print(f"ERROR: {msg}", file=sys.stderr)
        return 1

    compiled_patterns: List[Tuple[str, re.Pattern[str]]] = [
        (label, re.compile(pat, re.IGNORECASE))
        for label, pat in DEFAULT_FORBIDDEN_PATTERNS
    ]
    for idx, extra in enumerate(args.extra_forbidden, start=1):
        compiled_patterns.append((f"custom-{idx}", re.compile(extra, re.IGNORECASE)))

    binaries, shared_libs = collect_targets(target)

    all_libs: Set[str] = set()
    binary_imports: Dict[str, List[str]] = {}
    warnings: List[str] = []
    inspection_errors: List[str] = []
    violations: List[Dict[str, str]] = []
    seen_violations: Set[Tuple[str, str, str]] = set()

    def record_violation(source: str, library: str, rule: str) -> None:
        key = (source, library, rule)
        if key not in seen_violations:
            seen_violations.add(key)
            violations.append(
                {"source": source, "library": library, "rule": rule}
            )

    for lib_path in shared_libs:
        rel = (
            str(lib_path.relative_to(target))
            if target.is_dir()
            else lib_path.name
        )
        all_libs.add(lib_path.name)
        hit = match_forbidden(lib_path.name, compiled_patterns)
        if hit:
            record_violation(f"bundled:{rel}", lib_path.name, hit)

    for bin_path in binaries:
        rel = (
            str(bin_path.relative_to(target))
            if target.is_dir()
            else bin_path.name
        )
        imports, warn = inspect_binary(bin_path)
        if warn:
            warnings.append(warn)
            inspection_errors.append(f"{rel}: {warn}")
        unique_imports = sorted(set(imports))
        binary_imports[rel] = unique_imports
        for imp in unique_imports:
            all_libs.add(imp)
            hit = match_forbidden(imp, compiled_patterns)
            if hit:
                record_violation(f"import:{rel}", imp, hit)

    sorted_libs = sorted(all_libs, key=str.lower)
    is_commercial = args.flavor == "commercial"
    passed = (
        (len(violations) == 0 and len(inspection_errors) == 0)
        if is_commercial
        else True
    )

    report = {
        "ok": passed,
        "flavor": args.flavor,
        "target": str(target),
        "platform": platform.system(),
        "binaries_inspected": len(binaries),
        "bundled_shared_libs": len(shared_libs),
        "detected_libraries": sorted_libs,
        "gpl_matches": violations,
        "inspection_errors": inspection_errors,
        "warnings": sorted(set(warnings)),
    }

    if args.as_json:
        print(json.dumps(report, indent=2))
    else:
        print(f"YACut License Compliance Check ({args.flavor.upper()})")
        print(f"Target              : {target}")
        print(f"Binaries inspected  : {len(binaries)}")
        print(f"Bundled shared libs : {len(shared_libs)}")
        print(f"Unique libs found   : {len(sorted_libs)}")
        if warnings:
            print("Warnings:")
            for w in sorted(set(warnings)):
                print(f"  - {w}")
        if args.flavor == "agpl":
            if sorted_libs:
                print("Detected libraries:")
                for lib in sorted_libs:
                    print(f"  - {lib}")
            if violations:
                print(
                    f"Note: {len(violations)} GPL/nonfree library match(es) "
                    "detected (permitted in AGPL mode)."
                )
            print("Result: PASS (AGPL compliance inventory complete).")
        else:
            if inspection_errors:
                print(
                    "BINARY INSPECTION FAILED (cannot verify commercial license compliance):"
                )
                for err in inspection_errors:
                    print(f"  [FAIL] {err}")
            if violations:
                print("FORBIDDEN GPL/NONFREE LIBRARIES DETECTED:")
                for v in violations:
                    print(
                        f"  [FAIL] rule={v['rule']} lib={v['library']} "
                        f"via={v['source']}"
                    )
            if not passed:
                if violations and inspection_errors:
                    print(
                        "Result: FAIL (forbidden GPL/nonfree libraries detected and "
                        "binary inspection failed)."
                    )
                elif inspection_errors:
                    print(
                        "Result: FAIL (unable to inspect binary imports for "
                        "commercial compliance; install objdump/dumpbin/otool/ldd/readelf)."
                    )
                else:
                    print(
                        "Result: FAIL (commercial build MUST NOT link or bundle "
                        "GPL/nonfree libraries)."
                    )
            else:
                print("Result: PASS (no forbidden GPL/nonfree libraries found).")

    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
