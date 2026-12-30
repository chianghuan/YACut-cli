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
            run_cmd(
                [
                    "git",
                    "-c",
                    "http.lowSpeedLimit=1000",
                    "-c",
                    "http.lowSpeedTime=30",
                    "fetch",
                    "--depth",
                    "1",
                    "origin",
                    commit,
                ],
                cwd=repo_dir,
            )
            run_cmd(["git", "checkout", "-q", "-f", "FETCH_HEAD"], cwd=repo_dir)
            return
        except Exception as exc:  # noqa: BLE001
            last_err = exc
            print(f"[skia-build] Fetch from {candidate_url} failed: {exc}", file=sys.stderr)
    raise RuntimeError(f"Failed to fetch {commit} into {repo_dir}: {last_err}")


def ensure_gn_binary(skia_src: Path, gn_override: Optional[str] = None) -> Path:
    explicit_gn = gn_override or os.environ.get("YACUT_GN_BIN")
    if explicit_gn:
        gn_path = Path(explicit_gn).resolve()
        if gn_path.is_file():
            return gn_path
        raise RuntimeError(f"Explicit gn binary not found: {gn_path}")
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


def detect_windows_vc() -> Optional[Path]:
    vc_env = os.environ.get("VCINSTALLDIR")
    if vc_env and Path(vc_env).is_dir():
        return Path(vc_env).resolve()

    if os.name == "nt":
        pf86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
        vswhere = Path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
        if vswhere.is_file():
            proc = subprocess.run(
                [
                    str(vswhere),
                    "-latest",
                    "-products",
                    "*",
                    "-requires",
                    "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-property",
                    "installationPath",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                check=False,
            )
            install_root = proc.stdout.strip()
            if install_root:
                vc_dir = Path(install_root) / "VC"
                if vc_dir.is_dir():
                    return vc_dir.resolve()

        cl_bin = shutil.which("cl")
        if cl_bin:
            p = Path(cl_bin).resolve()
            for parent in p.parents:
                if parent.name.lower() == "vc" and (parent / "Tools" / "MSVC").is_dir():
                    return parent
    return None


def detect_windows_sdk() -> Optional[Path]:
    sdk_env = os.environ.get("WindowsSdkDir")
    if sdk_env and Path(sdk_env).is_dir():
        return Path(sdk_env).resolve()

    if os.name == "nt":
        try:
            import winreg  # type: ignore[import-not-found]

            for key_path in (
                r"SOFTWARE\Microsoft\Windows Kits\Installed Roots",
                r"SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots",
            ):
                try:
                    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, key_path) as key:
                        val, _ = winreg.QueryValueEx(key, "KitsRoot10")
                        if val and (Path(val) / "Include").is_dir():
                            return Path(val).resolve()
                except OSError:
                    continue
        except ImportError:
            pass

        default_sdk = Path(r"C:\Program Files (x86)\Windows Kits\10")
        if (default_sdk / "Include").is_dir():
            return default_sdk
    return None


def resolve_android_ndk(cli_ndk: Optional[str]) -> Optional[Path]:
    for raw in (
        cli_ndk,
        os.environ.get("ANDROID_NDK_HOME"),
        os.environ.get("ANDROID_NDK_ROOT"),
        os.environ.get("ANDROID_NDK"),
    ):
        if raw and Path(raw).is_dir():
            return Path(raw).resolve()

    for sdk_env in (os.environ.get("ANDROID_HOME"), os.environ.get("ANDROID_SDK_ROOT")):
        if not sdk_env:
            continue
        ndk_parent = Path(sdk_env) / "ndk"
        if ndk_parent.is_dir():
            candidates = sorted(
                (p for p in ndk_parent.iterdir() if (p / "toolchains" / "llvm" / "prebuilt").is_dir()),
                key=lambda p: p.name,
                reverse=True,
            )
            if candidates:
                return candidates[0].resolve()
    return None


def resolve_ohos_native_root(cli_ohos: Optional[str]) -> Optional[Path]:
    for raw in (
        cli_ohos,
        os.environ.get("OHOS_NATIVE_HOME"),
        os.environ.get("OHOS_NDK_HOME"),
        os.environ.get("OHOS_SDK_NATIVE"),
        os.environ.get("OHOS_SDK"),
        os.environ.get("DEVECO_SDK_HOME"),
    ):
        if not raw:
            continue
        base = Path(raw).resolve()
        for cand in (
            base,
            base / "native",
            base / "default" / "openharmony" / "native",
        ):
            if (cand / "llvm" / "bin").is_dir():
                return cand
    return None


def find_toolchain_bin(
    triplet: str,
    tool_stem: str,
    android_ndk: Optional[Path] = None,
    ohos_native: Optional[Path] = None,
) -> Optional[str]:
    exe = f"{tool_stem}.exe" if os.name == "nt" else tool_stem
    if triplet.startswith("android-") and android_ndk:
        sys_name = platform.system().lower()
        host_tag = (
            "windows-x86_64"
            if sys_name == "windows"
            else ("darwin-x86_64" if sys_name == "darwin" else "linux-x86_64")
        )
        cand = android_ndk / "toolchains" / "llvm" / "prebuilt" / host_tag / "bin" / exe
        if cand.is_file():
            return str(cand)
    if triplet.startswith("ohos-") and ohos_native:
        cand = ohos_native / "llvm" / "bin" / exe
        if cand.is_file():
            return str(cand)
    return None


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
        ndk_dir = resolve_android_ndk(android_ndk)
        if not ndk_dir:
            raise RuntimeError(
                "Android build requires --ndk or ANDROID_NDK_HOME / ANDROID_NDK_ROOT / ANDROID_HOME environment variable."
            )
        text += f'\nndk = "{ndk_dir.as_posix()}"\n'

    if triplet.startswith("ohos-"):
        native_root = resolve_ohos_native_root(ohos_sdk)
        if not native_root:
            raise RuntimeError(
                "OHOS build requires --ohos-sdk/--ohos-ndk or OHOS_NATIVE_HOME / OHOS_NDK_HOME / OHOS_SDK_NATIVE / DEVECO_SDK_HOME environment variable."
            )
        llvm_bin = native_root / "llvm" / "bin"
        sysroot = native_root / "sysroot"
        exe_sfx = ".exe" if os.name == "nt" else ""
        text += f'\ncc = "{(llvm_bin / f"clang{exe_sfx}").as_posix()}"\n'
        text += f'cxx = "{(llvm_bin / f"clang++{exe_sfx}").as_posix()}"\n'
        text += f'ar = "{(llvm_bin / f"llvm-ar{exe_sfx}").as_posix()}"\n'
        injected_cflags.append(f"--sysroot={sysroot.as_posix()}")

    if triplet.startswith("windows-"):
        win_vc = detect_windows_vc()
        if win_vc and re.search(r"^\s*win_vc\s*=", text, re.MULTILINE) is None:
            text += f'\nwin_vc = "{win_vc.as_posix()}"\n'
        win_sdk = detect_windows_sdk()
        if win_sdk and re.search(r"^\s*win_sdk\s*=", text, re.MULTILINE) is None:
            text += f'\nwin_sdk = "{win_sdk.as_posix()}"\n'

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
    android_ndk: Optional[Path] = None,
    ohos_native: Optional[Path] = None,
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
            win_vc = detect_windows_vc()
            if win_vc:
                msvc_root = win_vc / "Tools" / "MSVC"
                if msvc_root.is_dir():
                    for ver_dir in sorted(msvc_root.iterdir(), reverse=True):
                        cand = ver_dir / "bin" / "Hostx64" / "x64" / "lib.exe"
                        if cand.is_file():
                            lib_exe = str(cand)
                            break
        if not lib_exe:
            raise RuntimeError("Neither lib.exe nor llvm-lib found in PATH or MSVC installation to build Windows archive.")
        with tempfile.TemporaryDirectory(prefix="yacut_skia_lib_") as tmp_dir:
            rsp_file = Path(tmp_dir) / "objects.rsp"
            rsp_file.write_text("\n".join(f'"{o}"' for o in objects) + "\n", encoding="utf-8")
            run_cmd([lib_exe, "/NOLOGO", f"/OUT:{output_archive}", f"@{rsp_file}"])
        return False

    ar_bin = (
        find_toolchain_bin(triplet, "llvm-ar", android_ndk=android_ndk, ohos_native=ohos_native)
        or shutil.which("llvm-ar")
        or shutil.which("ar")
    )
    if not ar_bin:
        raise RuntimeError("Neither llvm-ar nor ar found in toolchain or PATH to build static archive.")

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

    strip_bin = (
        find_toolchain_bin(triplet, "llvm-strip", android_ndk=android_ndk, ohos_native=ohos_native)
        or shutil.which("llvm-strip")
        or (shutil.which("strip") if not triplet.startswith(("android-", "ohos-")) else None)
    )
    with tempfile.TemporaryDirectory(prefix="yacut_skia_ar_") as tmp_dir:
        staged_objs: List[Path] = []
        for idx, obj in enumerate(objects):
            dst = Path(tmp_dir) / f"{idx:04d}_{obj.name}"
            shutil.copy2(obj, dst)
            staged_objs.append(dst)
        if strip_bin:
            batch_size = 100
            for start in range(0, len(staged_objs), batch_size):
                batch = staged_objs[start : start + batch_size]
                run_cmd([strip_bin, "--strip-debug", *[str(o) for o in batch]])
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


def verify_symbol_hygiene(
    archive_path: Path,
    triplet: str,
    android_ndk: Optional[Path] = None,
    ohos_native: Optional[Path] = None,
) -> None:
    if triplet.startswith("windows-"):
        return
    nm_bin = (
        find_toolchain_bin(triplet, "llvm-nm", android_ndk=android_ndk, ohos_native=ohos_native)
        or shutil.which("llvm-nm")
        or shutil.which("nm")
    )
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
    defined_syms: Set[str] = set()
    undef_codecs: Set[str] = set()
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
                undef_codecs.add(clean_sym)
            continue
        defined_syms.add(clean_sym)
        if clean_sym.startswith("FT_"):
            leaked_ft.add(clean_sym)
        elif clean_sym.startswith("hb_"):
            leaked_hb.add(clean_sym)

    dangling_codecs = undef_codecs - defined_syms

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
    parser.add_argument(
        "--ohos-sdk",
        "--ohos-ndk",
        dest="ohos_sdk",
        default=None,
        help="OpenHarmony native SDK directory (for ohos-* triplets).",
    )
    parser.add_argument(
        "--gn",
        default=None,
        help="Optional path to preinstalled gn binary (overrides PATH / bin/fetch-gn).",
    )
    parser.add_argument(
        "--dry-run-args",
        action="store_true",
        help="Generate and print args.gn for the target triplet without cloning or compiling.",
    )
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

    args_gn_text = prepare_args_gn(triplet, args_template, args.ndk, args.ohos_sdk)
    if args.dry_run_args:
        print(args_gn_text, end="")
        return 0

    meta = json.loads(VERSION_FILE.read_text(encoding="utf-8"))
    skia_src = args.skia_src.resolve()
    dest_root = (args.output_root or (PREBUILT_ROOT / triplet)).resolve()
    is_windows_msvc = triplet.startswith("windows-")
    resolved_android_ndk = resolve_android_ndk(args.ndk) if triplet.startswith("android-") else None
    resolved_ohos_native = resolve_ohos_native_root(args.ohos_sdk) if triplet.startswith("ohos-") else None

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

    needed_tags = required_external_tags(triplet, args_gn_text)
    for rel_dir, ext_info in meta.get("externals", {}).items():
        req_for = set(ext_info.get("required_for", ["all"]))
        if req_for & needed_tags:
            ensure_git_commit(
                skia_src / rel_dir,
                url=ext_info["url"],
                commit=ext_info["commit"],
                fallback_url=ext_info.get("mirror_url"),
            )

    gn_bin = ensure_gn_binary(skia_src, gn_override=args.gn)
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
    coalesced = build_single_static_archive(
        objects,
        merged_lib,
        triplet=triplet,
        android_ndk=resolved_android_ndk,
        ohos_native=resolved_ohos_native,
    )

    verify_symbol_hygiene(
        merged_lib,
        triplet=triplet,
        android_ndk=resolved_android_ndk,
        ohos_native=resolved_ohos_native,
    )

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
