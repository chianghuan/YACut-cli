#!/usr/bin/env python3
"""Bundle YACut.CLI and all non-system runtime shared libraries into a standalone dist tree.

Supports Windows (MinGW/MSYS2/MSVC via objdump), macOS (otool + install_name_tool + codesign),
and Linux (ldd + patchelf).
"""

from __future__ import annotations

import argparse
import collections
import os
import pathlib
import platform
import re
import shutil
import stat
import subprocess
import sys
from typing import Deque, Dict, Iterable, List, Optional, Set, Tuple


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
NOTICES_SCRIPT = pathlib.Path(__file__).resolve().parent / "generate-notices.py"

# Windows OS / system DLLs that must never be bundled.
WINDOWS_SYSTEM_DLLS: Set[str] = {
    "advapi32.dll",
    "avrt.dll",
    "bcrypt.dll",
    "bcryptprimitives.dll",
    "cabinet.dll",
    "cfgmgr32.dll",
    "combase.dll",
    "comctl32.dll",
    "comdlg32.dll",
    "crypt32.dll",
    "cryptbase.dll",
    "cryptui.dll",
    "d2d1.dll",
    "d3d9.dll",
    "d3d11.dll",
    "d3d12.dll",
    "dbghelp.dll",
    "dnsapi.dll",
    "dwmapi.dll",
    "dwrite.dll",
    "dxgi.dll",
    "dxva2.dll",
    "evr.dll",
    "gdi32.dll",
    "gdiplus.dll",
    "imagehlp.dll",
    "imm32.dll",
    "iphlpapi.dll",
    "kernel32.dll",
    "kernelbase.dll",
    "mf.dll",
    "mfplat.dll",
    "mfreadwrite.dll",
    "mfuuid.dll",
    "mmdevapi.dll",
    "mpr.dll",
    "msacm32.dll",
    "msi.dll",
    "msimg32.dll",
    "msvcrt.dll",
    "mswsock.dll",
    "ncrypt.dll",
    "netapi32.dll",
    "normaliz.dll",
    "ntdll.dll",
    "ole32.dll",
    "oleacc.dll",
    "oleaut32.dll",
    "opengl32.dll",
    "pdh.dll",
    "powrprof.dll",
    "propsys.dll",
    "psapi.dll",
    "rpcrt4.dll",
    "sechost.dll",
    "secur32.dll",
    "sensapi.dll",
    "setupapi.dll",
    "shcore.dll",
    "shell32.dll",
    "shlwapi.dll",
    "strmiids.dll",
    "ucrtbase.dll",
    "uiautomationcore.dll",
    "user32.dll",
    "userenv.dll",
    "usp10.dll",
    "uxtheme.dll",
    "version.dll",
    "vfw32.dll",
    "vulkan-1.dll",
    "winhttp.dll",
    "wininet.dll",
    "winmm.dll",
    "winspool.drv",
    "wintrust.dll",
    "ws2_32.dll",
    "wsock32.dll",
    "wtsapi32.dll",
}

WINDOWS_SYSTEM_PREFIXES = (
    "api-ms-win-",
    "ext-ms-win-",
)

LINUX_SYSTEM_EXACT_OR_PREFIX = (
    "libc.so",
    "libm.so",
    "libstdc++.so",
    "libgcc_s.so",
    "libpthread.so",
    "libdl.so",
    "librt.so",
    "libresolv.so",
    "libutil.so",
    "libnsl.so",
    "libanl.so",
    "ld-linux",
    "linux-vdso",
    "libvulkan.so",
    "libx11",
    "libgl",
    "libglx",
    "libegl",
    "libdrm.so",
    "libwayland-",
    "libasound.so",
)


def _run(
    cmd: List[str],
    check: bool = True,
    capture: bool = True,
    cwd: Optional[pathlib.Path] = None,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        check=check,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )


def _format_bytes(size: int) -> str:
    units = ("B", "KiB", "MiB", "GiB")
    value = float(size)
    for unit in units:
        if value < 1024.0 or unit == units[-1]:
            return f"{value:.2f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024.0
    return f"{size} B"


def _copy_file_writable(src: pathlib.Path, dst: pathlib.Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.resolve() != dst.resolve():
        shutil.copy2(src, dst)
    try:
        mode = dst.stat().st_mode
        dst.chmod(mode | stat.S_IWUSR)
    except OSError:
        pass


def _install_or_copy_binary(
    build_dir: pathlib.Path,
    output_dir: pathlib.Path,
    exe_name: str,
) -> pathlib.Path:
    """Run cmake --install; fall back to copying yacut(.exe) directly if needed."""
    output_dir.mkdir(parents=True, exist_ok=True)
    bin_dir = output_dir / "bin"
    target_exe = bin_dir / exe_name

    cmake_bin = shutil.which("cmake")
    install_succeeded = False
    if cmake_bin and (build_dir / "cmake_install.cmake").is_file():
        print(f"[bundle] Running cmake --install {build_dir} --prefix {output_dir}")
        proc = _run(
            [cmake_bin, "--install", str(build_dir), "--prefix", str(output_dir)],
            check=False,
            capture=True,
        )
        if proc.returncode == 0 and target_exe.is_file():
            install_succeeded = True
        else:
            msg = (proc.stderr or proc.stdout or "").strip()
            print(
                f"[bundle] cmake --install did not produce {target_exe} "
                f"(rc={proc.returncode}); falling back to direct copy."
            )
            if msg:
                print(f"[bundle] cmake --install output: {msg.splitlines()[-1]}")

    if not install_succeeded:
        candidates = [
            build_dir / "apps" / "yacut_cli" / exe_name,
            build_dir / "apps" / "yacut_cli" / "Release" / exe_name,
            build_dir / "apps" / "yacut_cli" / "RelWithDebInfo" / exe_name,
            build_dir / "bin" / exe_name,
            build_dir / exe_name,
        ]
        found = next((c for c in candidates if c.is_file()), None)
        if found is None:
            raise FileNotFoundError(
                f"Could not find built binary {exe_name} under {build_dir}. "
                f"Checked: {', '.join(str(c) for c in candidates)}"
            )
        print(f"[bundle] Copying {found} -> {target_exe}")
        _copy_file_writable(found, target_exe)

    # Ensure root licenses and schema docs are present in output_dir/share/yacut
    licenses_dir = output_dir / "share" / "yacut" / "licenses"
    licenses_dir.mkdir(parents=True, exist_ok=True)
    for lic_name in ("LICENSE", "LICENSE-COMMERCIAL.md"):
        src_lic = REPO_ROOT / lic_name
        dst_lic = licenses_dir / lic_name
        if src_lic.is_file() and not dst_lic.is_file():
            shutil.copy2(src_lic, dst_lic)

    schema_src = REPO_ROOT / "docs" / "schema"
    schema_dst = output_dir / "share" / "yacut" / "schema"
    if schema_src.is_dir() and not schema_dst.exists():
        shutil.copytree(schema_src, schema_dst)

    fonts_src = REPO_ROOT / "assets" / "fonts"
    fonts_dst = output_dir / "share" / "yacut" / "fonts"
    if fonts_src.is_dir() and not fonts_dst.exists():
        shutil.copytree(fonts_src, fonts_dst)

    return target_exe


# ---------------------------------------------------------------------------
# Windows DLL bundling
# ---------------------------------------------------------------------------

def _is_windows_system_dll(dll_name: str) -> bool:
    lower = dll_name.lower()
    if lower in WINDOWS_SYSTEM_DLLS:
        return True
    return any(lower.startswith(prefix) for prefix in WINDOWS_SYSTEM_PREFIXES)


def _rel_posix(path: pathlib.Path, base: pathlib.Path) -> str:
    """Compute a POSIX relative path robustly across Windows/MSYS2 Python 3.14 mixed separators."""
    return os.path.relpath(os.path.realpath(str(path)), os.path.realpath(str(base))).replace("\\", "/")


def _is_under_dir(path: pathlib.Path, parent: pathlib.Path) -> bool:
    try:
        rel = os.path.relpath(os.path.realpath(str(path)), os.path.realpath(str(parent)))
        return rel != ".." and not rel.startswith(".." + os.sep) and not os.path.isabs(rel)
    except ValueError:
        return False


def _is_msvc_build(build_dir: pathlib.Path) -> bool:
    """Detect whether build_dir was configured with MSVC via CMakeCache.txt."""
    cache_path = build_dir / "CMakeCache.txt"
    if not cache_path.is_file():
        return False
    try:
        text = cache_path.read_text(encoding="utf-8", errors="ignore")
    except OSError:
        return False
    for line in text.splitlines():
        if line.startswith("CMAKE_CXX_COMPILER_ID:"):
            if line.partition("=")[2].strip() == "MSVC":
                return True
        elif line.startswith("CMAKE_CXX_COMPILER:FILEPATH="):
            compiler_name = pathlib.Path(line.partition("=")[2].strip()).name.lower()
            if compiler_name == "cl.exe":
                return True
    return False


def _windows_search_dirs(build_dir: pathlib.Path, bin_dir: pathlib.Path) -> Tuple[List[pathlib.Path], List[pathlib.Path]]:
    """Return (non_system_dirs, system_dirs) for Windows DLL resolution."""
    sys_root = pathlib.Path(os.environ.get("SystemRoot", r"C:\Windows"))
    system_dirs = [
        sys_root / "System32",
        sys_root / "SysWOW64",
        sys_root,
    ]

    raw_candidates: List[pathlib.Path] = [
        bin_dir,
        build_dir / "apps" / "yacut_cli",
        build_dir / "bin",
        build_dir,
    ]

    is_msvc = _is_msvc_build(build_dir)

    # 可选依赖（典型是 OpenColorIO）的运行时 DLL 目录：放在 PATH 与工具探测之前，
    # 确保显式指定的 MSVC/自定义依赖优先于系统 PATH 中的 MSYS2/MinGW DLL。
    extra_dirs = os.environ.get("YACUT_BUNDLE_EXTRA_DLL_DIRS", "")
    for extra in extra_dirs.split(os.pathsep):
        if extra.strip():
            raw_candidates.append(pathlib.Path(extra.strip()))
    for ocio_root in (os.environ.get("OCIO_ROOT"), os.environ.get("OpenColorIO_DIR")):
        if ocio_root:
            ocio_path = pathlib.Path(ocio_root)
            raw_candidates.append(ocio_path / "bin")
            raw_candidates.append(ocio_path / ".." / "bin")
            raw_candidates.append(ocio_path / ".." / ".." / ".." / "bin")
    raw_candidates.append(build_dir.parent / "tools" / "ocio" / "bin")

    # Compiler / toolchain / known library directories
    probe_tools: Tuple[str, ...] = (
        ("avcodec-63.dll", "avcodec-62.dll", "avcodec-61.dll", "ffmpeg")
        if is_msvc
        else ("g++", "clang++", "objdump", "avcodec-63.dll", "avcodec-62.dll", "avcodec-61.dll", "ffmpeg")
    )
    for probe_tool in probe_tools:
        found = shutil.which(probe_tool)
        if found:
            raw_candidates.append(pathlib.Path(found).resolve().parent)

    # PATH entries
    for entry in os.environ.get("PATH", "").split(os.pathsep):
        if entry.strip():
            raw_candidates.append(pathlib.Path(entry.strip()))

    # Common MSYS2 fallback locations (skipped for MSVC builds to avoid MinGW DLL contamination)
    if not is_msvc:
        for fallback in (r"C:\msys64\ucrt64\bin", r"C:\msys64\mingw64\bin"):
            raw_candidates.append(pathlib.Path(fallback))

    non_system_dirs: List[pathlib.Path] = []
    seen: Set[str] = set()
    for d in raw_candidates:
        if not d.is_dir():
            continue
        if _is_under_dir(d, sys_root):
            continue
        norm = str(d.resolve()).lower()
        if norm not in seen:
            seen.add(norm)
            non_system_dirs.append(d.resolve())

    return non_system_dirs, [d for d in system_dirs if d.is_dir()]


def _find_objdump() -> str:
    for candidate in ("objdump", "llvm-objdump"):
        found = shutil.which(candidate)
        if found:
            return found
    for fallback in (
        r"C:\msys64\ucrt64\bin\objdump.exe",
        r"C:\msys64\mingw64\bin\objdump.exe",
    ):
        if pathlib.Path(fallback).is_file():
            return fallback
    raise RuntimeError("objdump not found in PATH; required to inspect Windows PE imports.")


def _windows_pe_imports(objdump: str, binary_path: pathlib.Path) -> List[str]:
    proc = _run([objdump, "-p", str(binary_path)], check=True, capture=True)
    imports: List[str] = []
    for line in proc.stdout.splitlines():
        m = re.search(r"DLL Name:\s*(\S+)", line)
        if m:
            imports.append(m.group(1).strip())
    return imports


def _find_dll_in_dirs(dll_name: str, dirs: Iterable[pathlib.Path]) -> Optional[pathlib.Path]:
    lower_target = dll_name.lower()
    for d in dirs:
        direct = d / dll_name
        if direct.is_file():
            return direct
        # Case-insensitive fallback if filesystem or naming differs
        try:
            for item in d.iterdir():
                if item.name.lower() == lower_target and item.is_file():
                    return item
        except OSError:
            continue
    return None


def _bundle_windows(
    exe_path: pathlib.Path,
    build_dir: pathlib.Path,
    output_dir: pathlib.Path,
) -> List[pathlib.Path]:
    objdump = _find_objdump()
    bin_dir = output_dir / "bin"
    non_system_dirs, system_dirs = _windows_search_dirs(build_dir, bin_dir)

    queue: Deque[pathlib.Path] = collections.deque([exe_path])
    visited_files: Set[str] = {str(exe_path.resolve()).lower()}
    bundled: Dict[str, pathlib.Path] = {}
    unresolved: Set[str] = set()

    while queue:
        current = queue.popleft()
        for dll_name in _windows_pe_imports(objdump, current):
            dll_lower = dll_name.lower()
            if _is_windows_system_dll(dll_name):
                continue
            if dll_lower in bundled:
                continue

            src = _find_dll_in_dirs(dll_name, non_system_dirs)
            if src is None:
                # If present in Windows System32/SysWOW64, treat as OS system DLL.
                if _find_dll_in_dirs(dll_name, system_dirs) is not None:
                    continue
                unresolved.add(dll_name)
                continue

            dst = bin_dir / src.name
            if src.resolve() != dst.resolve():
                _copy_file_writable(src, dst)
            bundled[dll_lower] = dst

            dst_key = str(dst.resolve()).lower()
            if dst_key not in visited_files:
                visited_files.add(dst_key)
                queue.append(dst)

    if unresolved:
        print(
            "[bundle] WARNING: Could not locate the following non-system DLLs: "
            + ", ".join(sorted(unresolved))
        )

    return sorted(bundled.values(), key=lambda p: p.name.lower())


# ---------------------------------------------------------------------------
# macOS dylib bundling
# ---------------------------------------------------------------------------

def _macos_otool_deps(binary_path: pathlib.Path) -> List[str]:
    proc = _run(["otool", "-L", str(binary_path)], check=True, capture=True)
    deps: List[str] = []
    lines = proc.stdout.splitlines()
    # First line is the binary path itself; skip it.
    for line in lines[1:]:
        stripped = line.strip()
        if not stripped:
            continue
        dep = stripped.split(" (", 1)[0].strip()
        if dep:
            deps.append(dep)
    return deps


def _macos_is_system_lib(dep: str) -> bool:
    return dep.startswith("/System/") or dep.startswith("/usr/lib/")


def _macos_resolve_dep(
    dep: str,
    owner: pathlib.Path,
    extra_search_dirs: List[pathlib.Path],
) -> Optional[pathlib.Path]:
    if dep.startswith("/"):
        p = pathlib.Path(dep)
        return p.resolve() if p.exists() else None

    if dep.startswith("@loader_path/"):
        rel = dep[len("@loader_path/"):]
        p = owner.parent / rel
        if p.exists():
            return p.resolve()
    elif dep.startswith("@executable_path/"):
        rel = dep[len("@executable_path/"):]
        p = owner.parent / rel
        if p.exists():
            return p.resolve()
    elif dep.startswith("@rpath/"):
        rel = dep[len("@rpath/"):]
        for d in extra_search_dirs:
            p = d / rel
            if p.exists():
                return p.resolve()

    name = pathlib.Path(dep).name
    for d in extra_search_dirs:
        p = d / name
        if p.exists():
            return p.resolve()
    return None


def _bundle_macos(
    exe_path: pathlib.Path,
    build_dir: pathlib.Path,
    output_dir: pathlib.Path,
) -> List[pathlib.Path]:
    lib_dir = output_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)

    search_dirs = [
        lib_dir,
        build_dir,
        pathlib.Path("/opt/homebrew/lib"),
        pathlib.Path("/usr/local/lib"),
    ]
    for env_var in ("DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH"):
        for entry in os.environ.get(env_var, "").split(":"):
            if entry.strip():
                search_dirs.append(pathlib.Path(entry.strip()))
    search_dirs = [d for d in search_dirs if d.is_dir()]

    # Map original install name -> bundled dylib filename
    queue: Deque[Tuple[pathlib.Path, pathlib.Path]] = collections.deque([(exe_path, exe_path)])
    bundled: Dict[str, pathlib.Path] = {}
    rewrite_map: Dict[pathlib.Path, List[Tuple[str, str]]] = collections.defaultdict(list)
    seen_targets: Set[pathlib.Path] = {exe_path}

    while queue:
        target_bin, orig_source = queue.popleft()
        for dep in _macos_otool_deps(target_bin):
            if _macos_is_system_lib(dep):
                continue
            # Skip self-id line for dylibs
            if pathlib.Path(dep).name == target_bin.name and target_bin != exe_path:
                continue

            resolved = _macos_resolve_dep(dep, orig_source, search_dirs)
            if resolved is None:
                print(f"[bundle] WARNING: Unresolved macOS dylib: {dep} (from {target_bin.name})")
                continue

            dylib_name = pathlib.Path(dep).name if not dep.startswith("@") else resolved.name
            dst = lib_dir / dylib_name
            if dylib_name not in bundled:
                _copy_file_writable(resolved, dst)
                bundled[dylib_name] = dst

            new_ref = f"@executable_path/../lib/{dylib_name}"
            if dep != new_ref:
                rewrite_map[target_bin].append((dep, new_ref))

            if dst not in seen_targets:
                seen_targets.add(dst)
                queue.append((dst, resolved))

    # Rewrite install names and IDs
    for dylib_name, dylib_path in bundled.items():
        _run(
            ["install_name_tool", "-id", f"@executable_path/../lib/{dylib_name}", str(dylib_path)],
            check=True,
        )

    for target_bin, changes in rewrite_map.items():
        for old_ref, new_ref in changes:
            _run(
                ["install_name_tool", "-change", old_ref, new_ref, str(target_bin)],
                check=True,
            )

    # Ad-hoc sign all bundled dylibs and the main executable
    codesign = shutil.which("codesign")
    if not codesign:
        raise RuntimeError(
            "codesign not found in PATH; required to ad-hoc sign modified macOS binaries."
        )
    for dylib_path in sorted(bundled.values()):
        _run([codesign, "-f", "-s", "-", str(dylib_path)], check=True)
    _run([codesign, "-f", "-s", "-", str(exe_path)], check=True)

    return sorted(bundled.values(), key=lambda p: p.name.lower())


# ---------------------------------------------------------------------------
# Linux .so bundling
# ---------------------------------------------------------------------------

def _linux_is_system_so(so_name: str) -> bool:
    lower = so_name.lower()
    return any(lower.startswith(prefix) for prefix in LINUX_SYSTEM_EXACT_OR_PREFIX)


def _linux_ldd_deps(binary_path: pathlib.Path) -> List[Tuple[str, Optional[pathlib.Path]]]:
    proc = _run(["ldd", str(binary_path)], check=True, capture=True)
    results: List[Tuple[str, Optional[pathlib.Path]]] = []
    for line in proc.stdout.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if "=>" in stripped:
            left, right = stripped.split("=>", 1)
            so_name = left.strip()
            right_token = right.strip().split(" ", 1)[0]
            if right_token in ("not", ""):
                results.append((so_name, None))
            else:
                p = pathlib.Path(right_token)
                results.append((so_name, p if p.exists() else None))
        else:
            token = stripped.split(" ", 1)[0]
            if token.startswith("/"):
                p = pathlib.Path(token)
                results.append((p.name, p if p.exists() else None))
    return results


def _bundle_linux(
    exe_path: pathlib.Path,
    output_dir: pathlib.Path,
) -> List[pathlib.Path]:
    lib_dir = output_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)

    bundled: Dict[str, pathlib.Path] = {}
    unresolved: Set[str] = set()

    for so_name, resolved in _linux_ldd_deps(exe_path):
        if _linux_is_system_so(so_name):
            continue
        if resolved is None:
            unresolved.add(so_name)
            continue
        if so_name in bundled:
            continue

        dst = lib_dir / so_name
        _copy_file_writable(resolved.resolve(), dst)
        bundled[so_name] = dst

    if unresolved:
        print(
            "[bundle] WARNING: Unresolved Linux shared libraries: "
            + ", ".join(sorted(unresolved))
        )

    patchelf = shutil.which("patchelf")
    if patchelf:
        _run([patchelf, "--set-rpath", "$ORIGIN/../lib", str(exe_path)], check=True)
        for so_path in bundled.values():
            _run([patchelf, "--set-rpath", "$ORIGIN", str(so_path)], check=True)
    else:
        print("[bundle] Note: patchelf not found; relying on CMake INSTALL_RPATH ($ORIGIN/../lib).")

    return sorted(bundled.values(), key=lambda p: p.name.lower())


def _find_tool(name: str) -> Optional[str]:
    found = shutil.which(name)
    if found:
        return found
    exe_suffix = ".exe" if platform.system() == "Windows" else ""
    for fallback_dir in (
        r"C:\msys64\ucrt64\bin",
        r"C:\msys64\mingw64\bin",
        r"C:\msys64\clang64\bin",
    ):
        candidate = pathlib.Path(fallback_dir) / f"{name}{exe_suffix}"
        if candidate.is_file():
            return str(candidate)
    return None


def _strip_binary(
    binary_path: pathlib.Path,
    system: str,
    *,
    is_shared_lib: bool = False,
    symbols_dir: Optional[pathlib.Path] = None,
) -> Optional[pathlib.Path]:
    """Strip debug symbols from binary_path; optionally split detached debug info into symbols_dir."""
    strip_bin = _find_tool("strip")
    if not strip_bin:
        print(f"[bundle] Note: strip not found; keeping symbols in {binary_path.name}.")
        return None

    before = binary_path.stat().st_size
    detached_path: Optional[pathlib.Path] = None

    if symbols_dir is not None:
        symbols_dir.mkdir(parents=True, exist_ok=True)
        if system == "Darwin":
            dsymutil = shutil.which("dsymutil")
            if dsymutil:
                dsym_out = symbols_dir / f"{binary_path.name}.dSYM"
                if dsym_out.exists():
                    shutil.rmtree(dsym_out, ignore_errors=True)
                proc = _run([dsymutil, str(binary_path), "-o", str(dsym_out)], check=False, capture=True)
                if proc.returncode == 0 and dsym_out.exists():
                    detached_path = dsym_out
        else:
            objcopy_bin = _find_tool("objcopy")
            if objcopy_bin:
                debug_out = symbols_dir / f"{binary_path.name}.debug"
                proc = _run(
                    [objcopy_bin, "--only-keep-debug", str(binary_path), str(debug_out)],
                    check=False,
                    capture=True,
                )
                if proc.returncode == 0 and debug_out.is_file():
                    detached_path = debug_out

    if system == "Darwin":
        flag = "-x"
    elif is_shared_lib:
        flag = "--strip-unneeded"
    else:
        flag = "--strip-all"

    proc = _run([strip_bin, flag, str(binary_path)], check=False, capture=True)
    if proc.returncode != 0:
        print(f"[bundle] WARNING: strip failed for {binary_path.name} (exit {proc.returncode}); keeping unstripped.")
        return detached_path

    if detached_path is not None and system != "Darwin":
        objcopy_bin = _find_tool("objcopy")
        if objcopy_bin:
            # Run with cwd=symbols_dir so .gnu_debuglink stores only the basename (no build-machine path).
            _run(
                [objcopy_bin, f"--add-gnu-debuglink={detached_path.name}", str(binary_path)],
                check=False,
                capture=True,
                cwd=symbols_dir,
            )

    after = binary_path.stat().st_size
    sym_note = f" (detached -> {detached_path.name})" if detached_path is not None else ""
    print(f"[bundle] Stripped {binary_path.name}: {_format_bytes(before)} -> {_format_bytes(after)}{sym_note}")
    return detached_path


def _dir_total_size(root: pathlib.Path) -> int:
    total = 0
    for p in root.rglob("*"):
        if p.is_file() and not p.is_symlink():
            total += p.stat().st_size
    return total


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Bundle YACut.CLI binary, runtime shared libraries, and third-party notices."
    )
    parser.add_argument(
        "--build-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "build" / "host",
        help="CMake build directory (default: build/host).",
    )
    parser.add_argument(
        "--output-dir",
        type=pathlib.Path,
        default=REPO_ROOT / "build" / "dist",
        help="Output bundle directory (default: build/dist).",
    )
    parser.add_argument(
        "--flavor",
        choices=("agpl", "commercial"),
        default=None,
        help="Optional license flavor metadata (agpl|commercial).",
    )
    parser.add_argument(
        "--keep-symbols",
        action="store_true",
        help="Keep debug symbols in the bundled binary (by default symbols are stripped and split).",
    )
    parser.add_argument(
        "--symbols-dir",
        type=pathlib.Path,
        default=None,
        help="Directory to write detached .debug/.dSYM files (default: <output-dir>-symbols).",
    )
    return parser.parse_args(argv)


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    build_dir = args.build_dir.resolve()
    output_dir = args.output_dir.resolve()
    system = platform.system()

    exe_name = "yacut.exe" if system == "Windows" else "yacut"
    exe_path = _install_or_copy_binary(build_dir, output_dir, exe_name)
    detached_symbols: List[pathlib.Path] = []
    if not args.keep_symbols:
        symbols_dir = (
            args.symbols_dir.resolve()
            if args.symbols_dir is not None
            else output_dir.parent / f"{output_dir.name}-symbols"
        )
        sym = _strip_binary(exe_path, system, is_shared_lib=False, symbols_dir=symbols_dir)
        if sym is not None:
            detached_symbols.append(sym)
        stripped_seen: Set[pathlib.Path] = set()
        for lib_candidate in (
            output_dir / "bin" / "libyacut.dll",
            output_dir / "bin" / "yacut.dll",
            output_dir / "lib" / "libyacut.so",
            output_dir / "lib" / "libyacut.dylib",
        ):
            if lib_candidate.is_file():
                real_lib = lib_candidate.resolve()
                if real_lib in stripped_seen:
                    continue
                stripped_seen.add(real_lib)
                sym = _strip_binary(
                    real_lib, system, is_shared_lib=True, symbols_dir=symbols_dir
                )
                if sym is not None:
                    detached_symbols.append(sym)

    if system == "Windows":
        bundled_libs = _bundle_windows(exe_path, build_dir, output_dir)
        lib_label = "DLL(s)"
    elif system == "Darwin":
        bundled_libs = _bundle_macos(exe_path, build_dir, output_dir)
        lib_label = "dylib(s)"
    elif system == "Linux":
        bundled_libs = _bundle_linux(exe_path, output_dir)
        lib_label = "shared object(s)"
    else:
        raise RuntimeError(f"Unsupported platform: {system}")

    # Generate THIRD_PARTY_NOTICES.txt
    notices_out = output_dir / "share" / "yacut" / "licenses" / "THIRD_PARTY_NOTICES.txt"
    notice_cmd = [
        sys.executable,
        str(NOTICES_SCRIPT),
        "--repo-root",
        str(REPO_ROOT),
        "--output",
        str(notices_out),
    ]
    if args.flavor:
        notice_cmd.extend(["--flavor", args.flavor])
    _run(notice_cmd, check=True, capture=False)

    # 发布包完整性断言：由 CI 通过环境变量声明本次发布必须携带的 DLL（如 OpenColorIO_2_4.dll）。
    # 打包脚本只能按导入表递归收集，若某个可选后端未被正确解析，这里会让发布失败而不是静默出包。
    required = [
        name.strip()
        for name in os.environ.get("YACUT_BUNDLE_REQUIRED_DLLS", "").replace(";", ",").split(",")
        if name.strip()
    ]
    if required:
        present = {p.name.lower() for p in output_dir.rglob("*.dll")}
        missing = [name for name in required if name.lower() not in present]
        if missing:
            raise SystemExit(f"bundle: 发布包缺少必需的 DLL: {', '.join(missing)}")

    exe_size = exe_path.stat().st_size
    total_size = _dir_total_size(output_dir)
    print("")
    print("=== YACut.CLI Bundle Summary ===")
    print(f"  Output dir : {output_dir}")
    print(f"  Binary     : {_rel_posix(exe_path, output_dir)} ({_format_bytes(exe_size)})")
    print(f"  Bundled    : {len(bundled_libs)} {lib_label}")
    if detached_symbols:
        print(f"  Symbols    : {detached_symbols[0].parent} ({len(detached_symbols)} file(s))")
    print(f"  Notices    : {_rel_posix(notices_out, output_dir)}")
    print(f"  Total size : {_format_bytes(total_size)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
