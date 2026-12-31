#!/usr/bin/env python3
"""Generate THIRD_PARTY_NOTICES.txt for YACut.CLI distributions.

Scans repository LICENSE files and third_party/ license files, and appends
standard attribution notices for dynamically linked system/packaged libraries
(FFmpeg, OpenColorIO) and vendored libraries (Google Skia, Lua 5.4, miniz,
nlohmann/json, FreeType 2, HarfBuzz, SheenBidi, libunibreak, SPIRV-Cross,
glslang, Signalsmith Stretch & Signalsmith Linear).
"""

from __future__ import annotations

import argparse
import datetime as _dt
import os
import pathlib
import sys
from typing import Iterable, List, Optional, Tuple


def _rel_posix(path: pathlib.Path, base: pathlib.Path) -> str:
    """Compute a POSIX relative path robustly across Windows/MSYS2 Python 3.14 mixed separators."""
    rel = os.path.relpath(os.path.realpath(str(path)), os.path.realpath(str(base)))
    return rel.replace("\\", "/")


DEFAULT_REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


# Metadata for known vendored and external third-party components.
KNOWN_EXTERNAL_NOTICES: List[Tuple[str, str, str, str]] = [
    (
        "FFmpeg (libavformat, libavcodec, libavutil, libswresample, libswscale)",
        "LGPL-2.1-or-later / GPL-2.0-or-later (depends on build configuration)",
        "https://ffmpeg.org/",
        (
            "YACut.CLI uses FFmpeg libraries for media demuxing, muxing, decoding, "
            "encoding, and audio resampling.\n"
            "- In AGPL builds (YACUT_ALLOW_GPL_CODECS=ON), FFmpeg may be configured "
            "with GPL components (such as libx264/libx265) and distributed under GPL/AGPL.\n"
            "- In Commercial builds (YACUT_ALLOW_GPL_CODECS=OFF), FFmpeg is dynamically "
            "linked using an LGPL-2.1-or-later configuration without GPL codecs.\n"
            "FFmpeg is a trademark of Fabrice Bellard, originator of the FFmpeg project."
        ),
    ),
    (
        "OpenColorIO (v2)",
        "BSD-3-Clause",
        "https://opencolorio.org/",
        (
            "Copyright Contributors to the OpenColorIO Project.\n"
            "Redistribution and use in source and binary forms, with or without "
            "modification, are permitted provided that the conditions of the "
            "BSD 3-Clause License are met."
        ),
    ),
]

VENDORED_METADATA = {
    "skia": (
        "Google Skia (trimmed 2D vector engine + libexpat)",
        "BSD-3-Clause AND MIT",
        "https://skia.org/",
        "",
    ),
    "lua54": (
        "Lua 5.4",
        "MIT",
        "https://www.lua.org/",
        "",
    ),
    "miniz": (
        "miniz",
        "MIT",
        "https://github.com/richgel999/miniz",
        "",
    ),
    "nlohmann": (
        "nlohmann/json (JSON for Modern C++)",
        "MIT",
        "https://github.com/nlohmann/json",
        "",
    ),
    "freetype": (
        "FreeType 2",
        "FTL (FreeType License; GPLv2 explicitly not elected)",
        "https://freetype.org/",
        (
            "Portions of this software are copyright © 2026 The FreeType Project "
            "(www.freetype.org). All rights reserved.\n"
            "YACut.CLI uses FreeType 2 exclusively under the FreeType License (FTL); "
            "the alternative GPLv2 license is not elected."
        ),
    ),
    "harfbuzz": (
        "HarfBuzz",
        "MIT (Old MIT)",
        "https://harfbuzz.github.io/",
        "",
    ),
    "sheenbidi": (
        "SheenBidi",
        "Apache-2.0",
        "https://github.com/Tehreer/SheenBidi",
        "",
    ),
    "libunibreak": (
        "libunibreak",
        "Zlib",
        "https://github.com/adah1972/libunibreak",
        "",
    ),
    "spirv_cross": (
        "Khronos SPIRV-Cross",
        "Apache-2.0 OR MIT",
        "https://github.com/KhronosGroup/SPIRV-Cross",
        "",
    ),
    "glslang": (
        "Khronos glslang (GLSL Front-End & SPIR-V Code Generator)",
        "BSD-3-Clause AND Apache-2.0 AND MIT",
        "https://github.com/KhronosGroup/glslang",
        "",
    ),
    "signalsmith": (
        "Signalsmith Stretch & Signalsmith Linear",
        "MIT",
        "https://github.com/Signalsmith-Audio/signalsmith-stretch",
        (
            "Vendored header-only C++ libraries for pitch-preserving audio time-stretching:\n"
            "- Signalsmith Stretch (MIT): https://github.com/Signalsmith-Audio/signalsmith-stretch\n"
            "- Signalsmith Linear (MIT): https://github.com/Signalsmith-Audio/linear"
        ),
    ),
}

LICENSE_PATTERNS = ("LICENSE*", "LICENCE*", "COPYING*", "NOTICE*")
EXTRA_LICENSE_GLOBS = ("FTL*", "docs/FTL*", "signalsmith-linear/LICENSE*")
EXCLUDED_LICENSE_NAMES = frozenset({"gplv2.txt", "gplv2", "gpl-2.0.txt"})


def _read_text_safe(path: pathlib.Path, max_chars: Optional[int] = None) -> str:
    text = path.read_text(encoding="utf-8", errors="replace").strip()
    if max_chars is not None and len(text) > max_chars:
        text = text[:max_chars].rstrip() + "\n... [truncated]"
    return text


def _find_license_files(component_dir: pathlib.Path) -> List[pathlib.Path]:
    """Collect all matching license/notice files for a vendored component."""
    found: List[pathlib.Path] = []
    seen: set[str] = set()

    def _add_matches(pattern: str) -> None:
        for p in sorted(component_dir.glob(pattern), key=lambda path: path.as_posix().lower()):
            if not p.is_file():
                continue
            if p.name.lower() in EXCLUDED_LICENSE_NAMES:
                continue
            key = _rel_posix(p, component_dir).lower()
            if key not in seen:
                seen.add(key)
                found.append(p)

    for pattern in LICENSE_PATTERNS:
        _add_matches(pattern)
    for pattern in EXTRA_LICENSE_GLOBS:
        _add_matches(pattern)

    if found:
        return found

    # Fallback: check README* header if no explicit LICENSE/COPYING/NOTICE file exists
    readmes = sorted(
        (p for p in component_dir.glob("README*") if p.is_file()),
        key=lambda path: path.as_posix().lower(),
    )
    if readmes:
        return [readmes[0]]
    return []


def _iter_third_party_dirs(third_party_root: pathlib.Path) -> Iterable[pathlib.Path]:
    if not third_party_root.is_dir():
        return []
    return sorted(
        (p for p in third_party_root.iterdir() if p.is_dir() and not p.name.startswith(".")),
        key=lambda p: p.name.lower(),
    )


def generate_notices(repo_root: pathlib.Path, flavor: Optional[str] = None) -> str:
    now_utc = _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    lines: List[str] = []
    sep = "=" * 78
    subsep = "-" * 78

    lines.append(sep)
    lines.append("YACut.CLI - LICENSE & THIRD-PARTY NOTICES")
    lines.append(sep)
    lines.append(f"Generated (UTC): {now_utc}")
    if flavor:
        lines.append(f"Distribution Flavor: {flavor.upper()}")
    lines.append("")

    # 1. Project License Summary
    lines.append(subsep)
    lines.append("1. YACut.CLI PROJECT LICENSING")
    lines.append(subsep)
    commercial_md = repo_root / "LICENSE-COMMERCIAL.md"
    if commercial_md.is_file():
        lines.append(_read_text_safe(commercial_md))
        lines.append("")

    root_license = repo_root / "LICENSE"
    if root_license.is_file():
        lines.append("Primary Open-Source License (LICENSE):")
        # Include the header + first ~25 lines of AGPLv3 and reference full LICENSE file
        license_lines = _read_text_safe(root_license).splitlines()
        preview = "\n".join(license_lines[:24])
        lines.append(preview)
        if len(license_lines) > 24:
            lines.append("... (See bundled LICENSE file for full GNU AGPLv3 text.)")
        lines.append("")

    # 2. Vendored third_party/ components
    lines.append(sep)
    lines.append("2. VENDORED THIRD-PARTY LIBRARIES (third_party/)")
    lines.append(sep)
    lines.append("")

    third_party_root = repo_root / "third_party"
    found_vendored = False
    for comp_dir in _iter_third_party_dirs(third_party_root):
        found_vendored = True
        key = comp_dir.name.lower()
        display_name, spdx, homepage, extra_notice = VENDORED_METADATA.get(
            key, (comp_dir.name, "See license text below", "", "")
        )
        lines.append(subsep)
        lines.append(f"Component: {display_name} (third_party/{comp_dir.name})")
        lines.append(f"License:   {spdx}")
        if homepage:
            lines.append(f"Homepage:  {homepage}")
        lines.append(subsep)
        if extra_notice:
            lines.append(extra_notice)
            lines.append("")

        lic_files = _find_license_files(comp_dir)
        if lic_files:
            for idx, lic_file in enumerate(lic_files):
                if idx > 0:
                    lines.append("")
                is_readme = lic_file.name.upper().startswith("README")
                lines.append(f"Source: {_rel_posix(lic_file, repo_root)}")
                lines.append("")
                lines.append(_read_text_safe(lic_file, max_chars=2500 if is_readme else None))
        else:
            lines.append("(No standalone license file found in component directory.)")
        lines.append("")

    if not found_vendored:
        lines.append("(No vendored components found under third_party/.)")
        lines.append("")

    # 3. Dynamically linked / external libraries
    lines.append(sep)
    lines.append("3. DYNAMICALLY LINKED / EXTERNAL THIRD-PARTY LIBRARIES")
    lines.append(sep)
    lines.append("")

    for name, spdx, homepage, notice_body in KNOWN_EXTERNAL_NOTICES:
        lines.append(subsep)
        lines.append(f"Component: {name}")
        lines.append(f"License:   {spdx}")
        lines.append(f"Homepage:  {homepage}")
        lines.append(subsep)
        lines.append(notice_body)
        lines.append("")

    # 4. Bundled default SIL OFL-1.1 fallback fonts (assets/fonts/)
    fonts_dir = repo_root / "assets" / "fonts"
    if fonts_dir.is_dir():
        font_lics = sorted(fonts_dir.glob("LICENSE*"), key=lambda p: p.name.lower())
        if font_lics:
            lines.append(sep)
            lines.append("4. BUNDLED DEFAULT FALLBACK FONTS (assets/fonts/ -> share/yacut/fonts/)")
            lines.append(sep)
            lines.append("")
            font_meta = [
                (
                    "Inter Variable (Inter-Variable.ttf)",
                    "SIL Open Font License 1.1 (OFL-1.1)",
                    "https://github.com/rsms/inter",
                    fonts_dir / "LICENSE-Inter-OFL.txt",
                ),
                (
                    "Noto Sans SC Regular (NotoSansSC-Regular.otf)",
                    "SIL Open Font License 1.1 (OFL-1.1)",
                    "https://github.com/notofonts/noto-cjk",
                    fonts_dir / "LICENSE-NotoSansSC-OFL.txt",
                ),
            ]
            for display_name, spdx, homepage, lic_path in font_meta:
                if not lic_path.is_file():
                    continue
                lines.append(subsep)
                lines.append(f"Component: {display_name}")
                lines.append(f"License:   {spdx}")
                lines.append(f"Homepage:  {homepage}")
                lines.append(subsep)
                lines.append(f"Source: {_rel_posix(lic_path, repo_root)}")
                lines.append("")
                lines.append(_read_text_safe(lic_path))
                lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate THIRD_PARTY_NOTICES.txt for YACut.CLI."
    )
    parser.add_argument(
        "--repo-root",
        type=pathlib.Path,
        default=DEFAULT_REPO_ROOT,
        help="Path to repository root (default: auto-detected).",
    )
    parser.add_argument(
        "--output",
        "-o",
        type=pathlib.Path,
        required=True,
        help="Destination path for THIRD_PARTY_NOTICES.txt.",
    )
    parser.add_argument(
        "--flavor",
        choices=("agpl", "commercial"),
        default=None,
        help="Optional build/distribution flavor.",
    )
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    repo_root = args.repo_root.resolve()
    output_path = args.output.resolve()

    content = generate_notices(repo_root=repo_root, flavor=args.flavor)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(content, encoding="utf-8", newline="\n")
    print(f"[notices] Wrote {output_path} ({len(content.encode('utf-8'))} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
