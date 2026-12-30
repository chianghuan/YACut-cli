#!/usr/bin/env python3
"""Build trimmed Google Skia single static archive (libyacut_skia.a / yacut_skia.lib).

Fetches the pinned Skia commit and minimal external dependencies from
scripts/skia/skia_version.json, generates out/<triplet>/args.gn from
scripts/skia/args/<triplet>.gn, builds :skia + modules/svg:svg +
modules/skottie:skottie via GN + Ninja, coalesces and strips internal object
symbol bloat into a single static library under third_party/skia/prebuilt/<triplet>/lib/,
extracts minimal headers, and verifies archive size + zero FreeType/HarfBuzz
duplicate symbols.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
SKIA_ROOT = REPO_ROOT / "third_party" / "skia"
SKIA_SRC_DIR = SKIA_ROOT / "src"
PREBUILT_ROOT = SKIA_ROOT / "prebuilt"
VERSION_FILE = SCRIPT_DIR / "skia_version.json"
ARGS_DIR = SCRIPT_DIR / "args"

FORBIDDEN_PATH_TOKENS = ("/freetype/", "/freetype2/", "/harfbuzz/", "/icu/", "/icu4x/")
FORBIDDEN_NAME_PREFIXES = ("libfreetype.", "libharfbuzz.", "libicu.", "freetype.", "harfbuzz.", "icu.")
COMMON_UNUSED_OBJECT_STEMS = frozenset({
    "SkSLWGSLCodeGenerator",
    "SkSLGLSLCodeGenerator",
    "SkSVGDevice",
    "SkSVGCanvas",
    "SkSVGOpenTypeSVGDecoder",
})
UNUSED_METAL_OBJECT_STEMS = COMMON_UNUSED_OBJECT_STEMS | frozenset({
    "SkSLSPIRVCodeGenerator",
    "SkSLSPIRVValidator",
})
UNUSED_VULKAN_OBJECT_STEMS = COMMON_UNUSED_OBJECT_STEMS | frozenset({
    "SkSLMetalCodeGenerator",
})

HEADER_SEED_DIRS = (
    "include",
    "modules/svg/include",
    "modules/skottie/include",
    "modules/sksg/include",
    "modules/skresources/include",
    "modules/skshaper/include",
    "modules/skcms",
)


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


def run_cmd(cmd: Sequence[str], cwd: Optional[Path] = None, env: Optional[Dict[str, str]] = None) -> None:
    printable = " ".join(str(c) for c in cmd)
    if len(printable) > 240:
        printable = printable[:237] + "..."
    print(f"[skia-build] $ {printable}", flush=True)
    subprocess.run([str(c) for c in cmd], cwd=str(cwd) if cwd else None, env=env, check=True)


def git_head_commit(repo_dir: Path) -> Optional[str]:
    if not (repo_dir / ".git").exists():
        return None
    proc = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=str(repo_dir),
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return None
    return proc.stdout.strip()


def ensure_git_commit(repo_dir: Path, url: str, commit: str, fallback_url: Optional[str] = None) -> None:
    current = git_head_commit(repo_dir)
    if current == commit:
        print(f"[skia-build] Reusing {repo_dir.relative_to(REPO_ROOT)} @ {commit[:12]}", flush=True)
        return

    repo_dir.mkdir(parents=True, exist_ok=True)
    if not (repo_dir / ".git").exists():
        run_cmd(["git", "init", "-q"], cwd=repo_dir)

    urls = [u for u in (url, fallback_url) if u]
    last_err: Optional[Exception] = None
    for candidate_url in urls:
        try:
            subprocess.run(
                ["git", "remote", "remove", "origin"],
                cwd=str(repo_dir),
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )
            run_cmd(["git", "remote", "add", "origin", candidate_url], cwd=repo_dir)
            run_cmd(["git", "fetch", "--depth", "1", "origin", commit], cwd=repo_dir)
            run_cmd(["git", "checkout", "-q", "-f", "FETCH_HEAD"], cwd=repo_dir)
            return
        except Exception as exc:  # noqa: BLE001
            last_err = exc
            print(f"[skia-build] Fetch from {candidate_url} failed: {exc}", file=sys.stderr)
    raise RuntimeError(f"Failed to fetch {commit} into {repo_dir}: {last_err}")


def ensure_gn_binary(skia_src: Path) -> Path:
    exe_name = "gn.exe" if os.name == "nt" else "gn"
    local_gn = skia_src / "bin" / exe_name
    if local_gn.is_file() and os.access(local_gn, os.X_OK):
        return local_gn
    sys_gn = shutil.which("gn")
    if sys_gn:
        return Path(sys_gn)
    fetch_script = skia_src / "bin" / "fetch-gn"
    if not fetch_script.is_file():
        raise RuntimeError(f"Missing {fetch_script}; cannot bootstrap gn binary.")
    run_cmd([sys.executable, str(fetch_script)], cwd=skia_src)
    if not local_gn.is_file():
        raise RuntimeError(f"bin/fetch-gn did not produce {local_gn}")
    return local_gn


def find_ninja_binary(skia_src: Path) -> Path:
    sys_ninja = shutil.which("ninja")
    if sys_ninja:
        return Path(sys_ninja)
    exe_name = "ninja.exe" if os.name == "nt" else "ninja"
    for candidate in (
        skia_src / "bin" / exe_name,
        Path("/opt/homebrew/bin/ninja"),
        Path("/usr/local/bin/ninja"),
        Path.home() / ".homebrew" / "bin" / "ninja",
    ):
        if candidate.is_file():
            return candidate
    raise RuntimeError("ninja not found in PATH. Install ninja to build Skia.")


def inject_extra_cflags(args_text: str, extra_flags: Sequence[str]) -> str:
    if not extra_flags:
        return args_text
    formatted = "".join(f'  "{flag}",\n' for flag in extra_flags)
    pattern = re.compile(r"(extra_cflags\s*=\s*\[\s*\n)", re.MULTILINE)
    if pattern.search(args_text):
        return pattern.sub(r"\1" + formatted, args_text, count=1)
    flags_list = ", ".join(f'"{f}"' for f in extra_flags)
    return args_text.rstrip() + f"\nextra_cflags = [ {flags_list} ]\n"


def prepare_args_gn(
    triplet: str,
    template_path: Path,
    android_ndk: Optional[str],
    ohos_sdk: Optional[str],
) -> str:
    text = template_path.read_text(encoding="utf-8")
    injected_cflags: List[str] = []

    uses_sys_ft = (
        re.search(r"^\s*skia_use_freetype\s*=\s*true\b", text, re.MULTILINE) is not None
        and re.search(r"^\s*skia_use_system_freetype2\s*=\s*true\b", text, re.MULTILINE) is not None
    )
    if uses_sys_ft:
        ft_config = (REPO_ROOT / "third_party" / "freetype" / "config").resolve().as_posix()
        ft_include = (REPO_ROOT / "third_party" / "freetype" / "include").resolve().as_posix()
        text += f'\nskia_system_freetype2_include_path = "{ft_include}"\n'
        injected_cflags.append(f"-I{ft_config}")
        injected_cflags.append(f"-I{ft_include}")

    if triplet.startswith("linux-") and platform.system().lower() == "linux":
        try:
            is_native_linux = detect_host_triplet() == triplet
        except RuntimeError:
            is_native_linux = False
        if (
            is_native_linux
            and re.search(r"^\s*cc\s*=", text, re.MULTILINE) is None
            and shutil.which("clang")
            and shutil.which("clang++")
        ):
            text += '\ncc = "clang"\ncxx = "clang++"\n'

    if triplet.startswith("android-"):
        ndk_dir = (
            android_ndk
            or os.environ.get("ANDROID_NDK_HOME")
            or os.environ.get("ANDROID_NDK_ROOT")
            or os.environ.get("ANDROID_NDK")
        )
        if not ndk_dir:
            raise RuntimeError(
                "Android build requires --ndk or ANDROID_NDK_HOME / ANDROID_NDK_ROOT environment variable."
            )
        ndk_posix = Path(ndk_dir).resolve().as_posix()
        text += f'\nndk = "{ndk_posix}"\n'

    if triplet.startswith("ohos-"):
        sdk_dir = ohos_sdk or os.environ.get("OHOS_NDK_HOME") or os.environ.get("OHOS_SDK_NATIVE")
        if not sdk_dir:
            raise RuntimeError(
                "OHOS build requires --ohos-sdk or OHOS_NDK_HOME / OHOS_SDK_NATIVE environment variable."
            )
        native_root = Path(sdk_dir).resolve()
        llvm_bin = native_root / "llvm" / "bin"
        sysroot = native_root / "sysroot"
        text += f'\ncc = "{(llvm_bin / "clang").as_posix()}"\n'
        text += f'cxx = "{(llvm_bin / "clang++").as_posix()}"\n'
        text += f'ar = "{(llvm_bin / "llvm-ar").as_posix()}"\n'
        injected_cflags.append(f"--sysroot={sysroot.as_posix()}")

    return inject_extra_cflags(text, injected_cflags)


def object_source_stem(obj_path: Path) -> str:
    stem = obj_path.stem  # e.g. "libsvg.SkSVGOpenTypeSVGDecoder" or "SkSVGDevice"
    if "." in stem:
        return stem.rsplit(".", 1)[-1]
    return stem


def collect_object_files(out_dir: Path, triplet: str) -> List[Path]:
    is_win = triplet.startswith("windows-")
    is_apple = triplet.startswith(("macos-", "ios-"))
    ext = ".obj" if is_win else ".o"
    excluded_stems = UNUSED_METAL_OBJECT_STEMS if is_apple else UNUSED_VULKAN_OBJECT_STEMS

    obj_root = out_dir / "obj"
    objects: List[Path] = []
    for p in sorted(obj_root.rglob(f"*{ext}")):
        if not p.is_file():
            continue
        if object_source_stem(p) in excluded_stems:
            continue
        rel_posix = "/" + p.relative_to(obj_root).as_posix().lower()
        lower_name = p.name.lower()
        if any(tok in rel_posix for tok in FORBIDDEN_PATH_TOKENS) or lower_name.startswith(
            FORBIDDEN_NAME_PREFIXES
        ):
            continue
        objects.append(p)
    if not objects:
        raise RuntimeError(f"No compiled object files (*{ext}) found in {obj_root}")
    return objects


def build_single_static_archive(
    objects: Sequence[Path],
    output_archive: Path,
    triplet: str,
) -> bool:
    """Pack compiled objects into a single static archive; return True if coalesced via ld -r."""
    output_archive.parent.mkdir(parents=True, exist_ok=True)
    if output_archive.exists():
        output_archive.unlink()

    if triplet.startswith(("macos-", "ios-")):
        arch = "x86_64" if triplet.endswith("x86_64") else "arm64"
        if triplet.startswith("macos-"):
            plat_args = ["-platform_version", "macos", "12.0", "12.0"]
        elif triplet.startswith("ios-sim-"):
            plat_args = ["-platform_version", "ios-simulator", "15.0", "15.0"]
        else:
            plat_args = ["-platform_version", "ios", "15.0", "15.0"]

        with tempfile.TemporaryDirectory(prefix="yacut_skia_ld_") as tmp_dir:
            merged_o = Path(tmp_dir) / "yacut_skia.o"
            rsp_file = Path(tmp_dir) / "objects.filelist"
            rsp_file.write_text("\n".join(str(o) for o in objects) + "\n", encoding="utf-8")
            ld_cmd = [
                "xcrun",
                "ld",
                "-r",
                "-x",
                "-S",
                "-arch",
                arch,
                *plat_args,
                "-filelist",
                str(rsp_file),
                "-o",
                str(merged_o),
            ]
            run_cmd(ld_cmd)
            libtool = shutil.which("libtool") or "/usr/bin/libtool"
            run_cmd([libtool, "-static", "-no_warning_for_no_symbols", "-o", str(output_archive), str(merged_o)])
        return True

    if triplet.startswith("windows-"):
        lib_exe = shutil.which("lib") or shutil.which("llvm-lib")
        if not lib_exe:
            raise RuntimeError("Neither lib.exe nor llvm-lib found in PATH to build Windows archive.")
        with tempfile.TemporaryDirectory(prefix="yacut_skia_lib_") as tmp_dir:
            rsp_file = Path(tmp_dir) / "objects.rsp"
            rsp_file.write_text("\n".join(f'"{o}"' for o in objects) + "\n", encoding="utf-8")
            run_cmd([lib_exe, "/NOLOGO", f"/OUT:{output_archive}", f"@{rsp_file}"])
        return False

    ar_bin = shutil.which("llvm-ar") or shutil.which("ar")
    if not ar_bin:
        raise RuntimeError("Neither llvm-ar nor ar found in PATH to build static archive.")

    # Coalesce ELF objects on native Linux via `ld -r --discard-all --strip-debug` with an
    # explicit section-merging script. By default GNU `ld -r` leaves all C++ COMDAT `.text.*` /
    # `.rela.text.*` / `.rodata.*` sections unmerged (~60,000 section headers + `.shstrtab` +
    # `STT_SECTION` entries = ~12 MiB of pure ELF metadata bloat on top of ~6 MiB code/data).
    if triplet.startswith("linux-") and platform.system().lower() == "linux":
        try:
            is_native_linux = detect_host_triplet() == triplet
        except RuntimeError:
            is_native_linux = False
        ld_bin = shutil.which("ld") if is_native_linux else None
        if ld_bin:
            try:
                with tempfile.TemporaryDirectory(prefix="yacut_skia_ld_") as tmp_dir:
                    merged_o = Path(tmp_dir) / "yacut_skia.o"
                    rsp_file = Path(tmp_dir) / "objects.rsp"
                    lds_file = Path(tmp_dir) / "coalesce.lds"
                    rsp_file.write_text(
                        "\n".join(o.as_posix() for o in objects) + "\n", encoding="utf-8"
                    )
                    lds_file.write_text(
                        "SECTIONS {\n"
                        "  .text : { *(.text .text.* .gnu.linkonce.t.*) }\n"
                        "  .rodata : { *(.rodata .rodata.* .gnu.linkonce.r.*) }\n"
                        "  .data.rel.ro : { *(.data.rel.ro.local .data.rel.ro.local.* .data.rel.ro .data.rel.ro.*) }\n"
                        "  .data : { *(.data .data.* .gnu.linkonce.d.*) }\n"
                        "  .bss : { *(.bss .bss.* .gnu.linkonce.b.*) *(COMMON) }\n"
                        "  /DISCARD/ : { *(.comment) }\n"
                        "}\n",
                        encoding="utf-8",
                    )
                    run_cmd(
                        [
                            ld_bin,
                            "-r",
                            "--discard-all",
                            "--strip-debug",
                            "-T",
                            str(lds_file),
                            "-o",
                            str(merged_o),
                            f"@{rsp_file}",
                        ]
                    )
                    run_cmd([ar_bin, "rcs", str(output_archive), str(merged_o)])
                return True
            except Exception as exc:  # noqa: BLE001
                print(
                    f"[skia-build] Warning: ld -r coalescing failed ({exc}); falling back to ar.",
                    file=sys.stderr,
                )
                if output_archive.exists():
                    output_archive.unlink()

    strip_bin = shutil.which("llvm-strip") or shutil.which("strip")
    with tempfile.TemporaryDirectory(prefix="yacut_skia_ar_") as tmp_dir:
        staged_objs: List[Path] = []
        for idx, obj in enumerate(objects):
            dst = Path(tmp_dir) / f"{idx:04d}_{obj.name}"
            shutil.copy2(obj, dst)
            staged_objs.append(dst)
        if strip_bin:
            run_cmd([strip_bin, "--strip-debug", *[str(o) for o in staged_objs]])
        rsp_file = Path(tmp_dir) / "objects.rsp"
        rsp_file.write_text("\n".join(o.as_posix() for o in staged_objs) + "\n", encoding="utf-8")
        run_cmd([ar_bin, "rcs", str(output_archive), f"@{rsp_file}"])
    return False


def extract_minimal_headers(skia_src: Path, dest_include_root: Path) -> int:
    if dest_include_root.exists():
        shutil.rmtree(dest_include_root)
    dest_include_root.mkdir(parents=True, exist_ok=True)

    inc_re = re.compile(r'#\s*include\s*"([^"]+)"')
    seeds: List[str] = []
    for rel_base in HEADER_SEED_DIRS:
        base_dir = skia_src / rel_base
        if not base_dir.is_dir():
            continue
        for hdr in base_dir.rglob("*.h"):
            if hdr.is_file():
                seeds.append(hdr.relative_to(skia_src).as_posix())

    seen: Set[str] = set(seeds)
    queue: List[str] = list(seeds)
    while queue:
        rel = queue.pop()
        src_file = skia_src / rel
        if not src_file.is_file():
            continue
        text = src_file.read_text(encoding="utf-8", errors="ignore")
        parent_rel = Path(rel).parent
        for match in inc_re.findall(text):
            root_cand = Path(match)
            rel_cand = Path(os.path.normpath(str(parent_rel / match)))
            for cand in (root_cand, rel_cand):
                cand_posix = cand.as_posix()
                if cand_posix not in seen and (skia_src / cand_posix).is_file():
                    seen.add(cand_posix)
                    queue.append(cand_posix)
                    break

    for rel in sorted(seen):
        src_path = skia_src / rel
        dst_path = dest_include_root / rel
        dst_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_path, dst_path)

    # Prebuilt libyacut_skia is compiled without ASan (SK_SANITIZE_ADDRESS undefined).
    # Neutralize SkASAN.h in extracted headers so ASan-instrumented YACut builds preserve
    # identical skia_private::TArray struct layout across the prebuilt archive boundary.
    shim_asan = SKIA_ROOT / "shim" / "include" / "private" / "base" / "SkASAN.h"
    extracted_asan = dest_include_root / "include" / "private" / "base" / "SkASAN.h"
    if shim_asan.is_file() and extracted_asan.parent.is_dir():
        shutil.copy2(shim_asan, extracted_asan)

    return len(seen)


def sync_license_files(skia_src: Path) -> None:
    skia_lic = skia_src / "LICENSE"
    expat_lic = skia_src / "third_party" / "expat" / "LICENSE"
    if skia_lic.is_file() and not (SKIA_ROOT / "LICENSE").is_file():
        shutil.copy2(skia_lic, SKIA_ROOT / "LICENSE")
    if expat_lic.is_file() and not (SKIA_ROOT / "LICENSE-expat").is_file():
        shutil.copy2(expat_lic, SKIA_ROOT / "LICENSE-expat")


def verify_symbol_hygiene(archive_path: Path, triplet: str) -> None:
    if triplet.startswith("windows-"):
        return
    nm_bin = shutil.which("llvm-nm") or shutil.which("nm")
    if not nm_bin:
        print("[skia-build] Warning: nm not found, skipping symbol hygiene check.")
        return

    cmd = [nm_bin, "-g", str(archive_path)]
    proc = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    leaked_ft: Set[str] = set()
    leaked_hb: Set[str] = set()
    dangling_codecs: Set[str] = set()
    for line in proc.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) < 2:
            continue
        sym_type = parts[-2]
        sym_name = parts[-1]
        clean_sym = sym_name.lstrip("_")
        if sym_type == "U":
            if any(
                tok in clean_sym
                for tok in ("SkPngDecoder", "SkJpegDecoder", "SkWebpDecoder", "SkPngEncoder", "SkJpegEncoder")
            ):
                dangling_codecs.add(clean_sym)
            continue
        if clean_sym.startswith("FT_"):
            leaked_ft.add(clean_sym)
        elif clean_sym.startswith("hb_"):
            leaked_hb.add(clean_sym)

    if leaked_ft or leaked_hb or dangling_codecs:
        raise RuntimeError(
            f"Symbol hygiene check FAILED on {archive_path.name}: "
            f"defined FT_*={sorted(leaked_ft)[:10]}, defined hb_*={sorted(leaked_hb)[:10]}, "
            f"undefined disabled codecs={sorted(dangling_codecs)[:10]}"
        )
    print(
        f"[skia-build] Symbol hygiene PASS: 0 defined FT_*, 0 defined hb_*, "
        f"0 dangling codec symbols in {archive_path.name}"
    )


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def required_external_tags(triplet: str, args_gn_text: str) -> Set[str]:
    tags: Set[str] = {"all"}
    if re.search(r"^\s*skia_use_vulkan\s*=\s*true\b", args_gn_text, re.MULTILINE):
        tags.add("vulkan")
    if triplet.startswith("windows-"):
        tags.add("windows")
    return tags


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Build trimmed Skia static archive for YACut.")
    parser.add_argument(
        "--triplet",
        default=None,
        help="Target triplet (e.g. macos-arm64, linux-x86_64, windows-x86_64, android-arm64-v8a, ohos-arm64-v8a). Defaults to host.",
    )
    parser.add_argument(
        "--skia-src",
        type=Path,
        default=SKIA_SRC_DIR,
        help="Directory for Skia git source checkout (default: third_party/skia/src).",
    )
    parser.add_argument(
        "--output-root",
        type=Path,
        default=None,
        help="Destination prebuilt root (default: third_party/skia/prebuilt/<triplet>).",
    )
    parser.add_argument("--ndk", default=None, help="Android NDK directory (for android-* triplets).")
    parser.add_argument("--ohos-sdk", default=None, help="OpenHarmony native SDK directory (for ohos-* triplets).")
    parser.add_argument(
        "--max-size-mb",
        type=float,
        default=None,
        help="Hard fail threshold for merged archive size in MiB (default: 18.0 MiB coalesced, 32.0 MiB multi-object).",
    )
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    triplet = args.triplet or detect_host_triplet()
    args_template = ARGS_DIR / f"{triplet}.gn"
    if not args_template.is_file():
        available = ", ".join(sorted(p.stem for p in ARGS_DIR.glob("*.gn")))
        print(f"ERROR: Unsupported triplet '{triplet}'. Available templates: {available}", file=sys.stderr)
        return 1

    meta = json.loads(VERSION_FILE.read_text(encoding="utf-8"))
    skia_src = args.skia_src.resolve()
    dest_root = (args.output_root or (PREBUILT_ROOT / triplet)).resolve()
    is_windows_msvc = triplet.startswith("windows-")

    print(f"[skia-build] Target triplet : {triplet}")
    print(f"[skia-build] Skia revision  : {meta['branch']} @ {meta['commit']}")
    print(f"[skia-build] Output root    : {dest_root}")

    ensure_git_commit(
        skia_src,
        url=meta["repo"],
        commit=meta["commit"],
        fallback_url=meta.get("mirror_repo"),
    )
    sync_license_files(skia_src)

    args_gn_text = prepare_args_gn(triplet, args_template, args.ndk, args.ohos_sdk)
    needed_tags = required_external_tags(triplet, args_gn_text)
    for rel_dir, ext_info in meta.get("externals", {}).items():
        req_for = set(ext_info.get("required_for", ["all"]))
        if req_for & needed_tags:
            ensure_git_commit(skia_src / rel_dir, url=ext_info["url"], commit=ext_info["commit"])

    gn_bin = ensure_gn_binary(skia_src)
    ninja_bin = find_ninja_binary(skia_src)

    out_dir = skia_src / "out" / triplet
    out_dir.mkdir(parents=True, exist_ok=True)
    args_gn_path = out_dir / "args.gn"
    if args_gn_path.is_file() and args_gn_path.read_text(encoding="utf-8") != args_gn_text:
        if (out_dir / "obj").exists():
            shutil.rmtree(out_dir / "obj")
    for old_lib in list(out_dir.glob("*.a")) + list(out_dir.glob("*.lib")):
        old_lib.unlink()

    args_gn_path.write_text(args_gn_text, encoding="utf-8", newline="\n")
    run_cmd([str(gn_bin), "gen", str(out_dir)], cwd=skia_src)
    run_cmd(
        [str(ninja_bin), "-C", str(out_dir), ":skia", "modules/svg:svg", "modules/skottie:skottie"],
        cwd=skia_src,
    )

    objects = collect_object_files(out_dir, triplet=triplet)
    print(f"[skia-build] Coalescing {len(objects)} unique object files...", flush=True)

    lib_filename = "yacut_skia.lib" if is_windows_msvc else "libyacut_skia.a"
    merged_lib = dest_root / "lib" / lib_filename
    coalesced = build_single_static_archive(objects, merged_lib, triplet=triplet)

    verify_symbol_hygiene(merged_lib, triplet=triplet)

    hdr_count = extract_minimal_headers(skia_src, dest_root / "include")
    size_bytes = merged_lib.stat().st_size
    size_mib = size_bytes / (1024.0 * 1024.0)
    digest = sha256_file(merged_lib)

    manifest = {
        "version": meta["version"],
        "branch": meta["branch"],
        "commit": meta["commit"],
        "triplet": triplet,
        "library": f"lib/{lib_filename}",
        "size_bytes": size_bytes,
        "sha256": digest,
        "header_count": hdr_count,
    }
    (dest_root / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n"
    )

    max_size_mb = (
        args.max_size_mb
        if args.max_size_mb is not None
        else (18.0 if coalesced else 32.0)
    )
    print(f"[skia-build] Built {merged_lib}")
    print(f"[skia-build] Archive size   : {size_bytes} bytes ({size_mib:.2f} MiB, cap {max_size_mb:.2f} MiB)")
    print(f"[skia-build] SHA-256        : {digest}")
    print(f"[skia-build] Headers copied : {hdr_count}")

    if size_mib > max_size_mb:
        print(
            f"ERROR: Archive size {size_mib:.2f} MiB exceeds hard cap {max_size_mb:.2f} MiB!",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
