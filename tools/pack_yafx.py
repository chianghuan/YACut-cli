#!/usr/bin/env python3
"""Offline shader toolchain and .yafx effect package builder for YACut.

Compiles GLSL 450 fragment shaders into cross-platform SPIR-V 1.3 (Vulkan 1.1),
Metal Shading Language (MSL 2.3), and optionally precompiled macOS/iOS .metallib
archives, enforces all 4 cross-platform gates from docs/effect_package_design.md,
auto-generates uniform_buffer reflection metadata, and packs a deterministic .yafx
ZIP archive (and optional unpacked directory).
"""

from __future__ import annotations

import argparse
import json
import os
import posixpath
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path
from typing import Any

# ---- Constants & Cross-Platform Gate Policies --------------------------------

SPIRV_MAGIC = 0x07230203
MAX_SPIRV_VERSION = 0x00010300  # SPIR-V 1.3 (Vulkan 1.1)
OP_EXTENSION = 10
OP_CAPABILITY = 17

MAX_UBO_BYTES = 16384  # 16 KB per pass
MAX_TEXTURES = 8       # Mobile-safe subset (min maxPerStageDescriptorSampledImages = 16)

# Vulkan 1.1 mobile-safe capability whitelist (mirrors C++ spirv_validator).
ALLOWED_CAPABILITIES: dict[int, str] = {
    0: "Matrix",
    1: "Shader",
    43: "Sampled1D",
    44: "Image1D",
}

# Known rejected capability names for clear diagnostics.
KNOWN_CAPABILITY_NAMES: dict[int, str] = {
    0: "Matrix",
    1: "Shader",
    2: "Geometry",
    3: "Tessellation",
    4: "Addresses",
    5: "Linkage",
    6: "Kernel",
    7: "Vector16",
    8: "Float16Buffer",
    9: "Float16",
    10: "Float64",
    11: "Int64",
    12: "Int64Atomics",
    13: "ImageBasic",
    14: "ImageReadWrite",
    15: "ImageMipmap",
    17: "Pipes",
    18: "Groups",
    22: "Int16",
    23: "TessellationPointSize",
    24: "GeometryPointSize",
    25: "ImageGatherExtended",
    26: "StorageImageMultisample",
    27: "UniformBufferArrayDynamicIndexing",
    28: "SampledImageArrayDynamicIndexing",
    29: "StorageBufferArrayDynamicIndexing",
    30: "StorageImageArrayDynamicIndexing",
    31: "ClipDistance",
    32: "CullDistance",
    33: "ImageCubeArray",
    34: "SampleRateShading",
    43: "Sampled1D",
    44: "Image1D",
    50: "ImageQuery",
    51: "DerivativeControl",
    61: "GroupNonUniform",
    62: "GroupNonUniformVote",
    63: "GroupNonUniformArithmetic",
    64: "GroupNonUniformBallot",
    65: "GroupNonUniformShuffle",
    66: "GroupNonUniformShuffleRelative",
    67: "GroupNonUniformClustered",
    68: "GroupNonUniformQuad",
    4423: "SubgroupBallotKHR",
    4427: "SubgroupVoteKHR",
    5301: "RuntimeDescriptorArray",
    5302: "RuntimeDescriptorArrayEXT",
}

# Vulkan 1.1 core shaders must not depend on any OpExtension.
ALLOWED_EXTENSIONS: set[str] = set()

SYSTEM_UNIFORMS: set[str] = {
    "u_progress",
    "u_duration_sec",
    "u_resolution",
    "u_aspect",
}

# Map SPIRV-Cross reflection GLSL type names -> (manifest_type, std140_size_bytes).
GLSL_TYPE_INFO: dict[str, tuple[str, int]] = {
    "float": ("f32", 4),
    "int": ("i32", 4),
    "uint": ("u32", 4),
    "bool": ("bool", 4),
    "vec2": ("vec2", 8),
    "vec3": ("vec3", 12),
    "vec4": ("vec4", 16),
    "ivec2": ("ivec2", 8),
    "ivec3": ("ivec3", 12),
    "ivec4": ("ivec4", 16),
    "uvec2": ("uvec2", 8),
    "uvec3": ("uvec3", 12),
    "uvec4": ("uvec4", 16),
    "mat2": ("mat2", 32),
    "mat3": ("mat3", 48),
    "mat4": ("mat4", 64),
}

# Canonical AnimValueType aliases (matches yacut::core::parse_anim_value_type).
PARAM_TYPE_ALIASES: dict[str, str] = {
    "f64": "f64",
    "float": "f64",
    "double": "f64",
    "i64": "i64",
    "int": "i64",
    "int64": "i64",
    "bignumber": "bignumber",
    "big_number": "bignumber",
    "bool": "bool",
    "boolean": "bool",
    "vec2": "vec2",
    "vec3": "vec3",
    "vec4": "vec4",
    "rgba": "rgba",
    "color_rgba": "rgba",
    "color": "rgba",
    "string": "string",
}

VALID_KINDS = {"transition", "filter", "generator"}
VALID_TEX_SOURCES = {"input_a", "input_b", "package_asset", "prev_pass", "builtin"}
VALID_BUILTIN_TEXTURE_PATHS = {
    "black",
    "white",
    "transparent",
    "builtin:black",
    "builtin:white",
    "builtin:transparent",
}
VALID_TEX_FILTERS = {"linear", "nearest"}
VALID_TEX_ADDRESSES = {"clamp", "clamp_to_edge", "repeat", "mirrored_repeat"}
VALID_TEX_COLOR_MODES = {"data", "working_color"}

DETERMINISTIC_ZIP_TIME = (2026, 1, 1, 0, 0, 0)


class PackError(RuntimeError):
    """Raised when any toolchain, validation, or schema gate fails."""


# ---- Helpers -----------------------------------------------------------------


def run_cmd(cmd: list[str], verbose: bool = False) -> subprocess.CompletedProcess[str]:
    if verbose:
        print(f"[pack_yafx] $ {' '.join(cmd)}", file=sys.stderr)
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        detail = "\n".join(part for part in (proc.stdout.strip(), proc.stderr.strip()) if part)
        raise PackError(f"Command failed (exit {proc.returncode}): {' '.join(cmd)}\n{detail}")
    return proc


def require_tool(name: str) -> str:
    path = shutil.which(name)
    if not path:
        raise PackError(
            f"Required tool '{name}' not found in PATH. "
            f"Install glslang, spirv-tools, and spirv-cross."
        )
    return path


def normalize_rel_path(rel_path: str, field_label: str) -> str:
    if not isinstance(rel_path, str) or not rel_path.strip():
        raise PackError(f"{field_label} must be a non-empty relative path string")
    if rel_path.startswith("/") or rel_path.startswith("\\") or ":" in rel_path.split("/")[0]:
        raise PackError(f"{field_label} must be relative (got '{rel_path}')")
    norm = posixpath.normpath(rel_path.replace("\\", "/"))
    if norm in (".", "..") or norm.startswith("../") or "/../" in norm:
        raise PackError(f"{field_label} contains disallowed path traversal: '{rel_path}'")
    return norm


def has_apple_metal_sdk(sdk: str) -> bool:
    if sys.platform != "darwin":
        return False
    if not shutil.which("xcrun"):
        return False
    for tool in ("metal", "metallib"):
        res = subprocess.run(
            ["xcrun", "-sdk", sdk, "--find", tool],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            return False
    probe = subprocess.run(
        ["xcrun", "-sdk", sdk, "metal", "--version"],
        capture_output=True,
        text=True,
    )
    return probe.returncode == 0


# ---- Gate C: SPIR-V Binary Inspector -----------------------------------------


def inspect_spirv_binary(spv_path: Path) -> dict[str, Any]:
    """Validate SPIR-V header, version, OpCapability whitelist, and OpExtension whitelist."""
    data = spv_path.read_bytes()
    if len(data) < 20 or (len(data) % 4) != 0:
        raise PackError(f"Invalid SPIR-V binary size ({len(data)} bytes): {spv_path}")

    word_count_total = len(data) // 4
    words = struct.unpack(f"<{word_count_total}I", data)

    magic = words[0]
    if magic != SPIRV_MAGIC:
        raise PackError(f"Invalid SPIR-V magic 0x{magic:08x} (expected 0x{SPIRV_MAGIC:08x})")

    version = words[1]
    if version > MAX_SPIRV_VERSION:
        major = (version >> 16) & 0xFF
        minor = (version >> 8) & 0xFF
        raise PackError(
            f"SPIR-V version {major}.{minor} (0x{version:08x}) exceeds maximum allowed 1.3 "
            f"(0x{MAX_SPIRV_VERSION:08x})"
        )

    capabilities: list[str] = []
    extensions: list[str] = []

    idx = 5
    while idx < word_count_total:
        header = words[idx]
        opcode = header & 0xFFFF
        wc = header >> 16
        if wc == 0 or idx + wc > word_count_total:
            raise PackError(f"Malformed SPIR-V instruction at word {idx} (wc={wc})")

        if opcode == OP_CAPABILITY:
            if wc != 2:
                raise PackError(f"Malformed OpCapability at word {idx} (wc={wc})")
            cap_id = words[idx + 1]
            if cap_id not in ALLOWED_CAPABILITIES:
                cap_name = KNOWN_CAPABILITY_NAMES.get(cap_id, f"Unknown({cap_id})")
                raise PackError(
                    f"Disallowed SPIR-V OpCapability '{cap_name}' (id={cap_id}) in {spv_path.name}; "
                    f"allowed capabilities: {sorted(ALLOWED_CAPABILITIES.values())}"
                )
            capabilities.append(ALLOWED_CAPABILITIES[cap_id])
        elif opcode == OP_EXTENSION:
            if wc < 2:
                raise PackError(f"Malformed OpExtension at word {idx} (wc={wc})")
            raw_bytes = struct.pack(f"<{wc - 1}I", *words[idx + 1 : idx + wc])
            ext_name = raw_bytes.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
            if ext_name not in ALLOWED_EXTENSIONS:
                raise PackError(
                    f"Disallowed SPIR-V OpExtension '{ext_name}' in {spv_path.name}; "
                    f"Vulkan 1.1 core shaders must not require SPIR-V extensions"
                )
            extensions.append(ext_name)

        idx += wc

    return {
        "version_hex": f"0x{version:08x}",
        "version_str": f"{(version >> 16) & 0xFF}.{(version >> 8) & 0xFF}",
        "capabilities": capabilities,
        "extensions": extensions,
    }


# ---- Reflection & Contract Validation ----------------------------------------


def build_uniform_buffer_from_reflection(
    reflect: dict[str, Any],
    param_names: set[str],
    uniform_map: dict[str, str | None],
    has_script: bool,
    shader_label: str,
) -> dict[str, Any]:
    ubos = reflect.get("ubos", [])
    if len(ubos) > 1:
        raise PackError(
            f"Shader '{shader_label}' declares {len(ubos)} UBOs; at most 1 UBO at binding 0 is allowed"
        )
    if not ubos:
        return {"binding": 0, "size_bytes": 0, "fields": []}

    ubo = ubos[0]
    ubo_set = int(ubo.get("set", 0))
    ubo_binding = int(ubo.get("binding", 0))
    raw_block_size = int(ubo.get("block_size", 0))
    # Round UBO size up to 16-byte std140 / Metal constant-struct tail-padding alignment.
    block_size = (raw_block_size + 15) & ~15 if raw_block_size > 0 else 0

    if ubo_set != 0 or ubo_binding != 0:
        raise PackError(
            f"Shader '{shader_label}' UBO must use layout(set = 0, binding = 0, std140), "
            f"got set={ubo_set}, binding={ubo_binding}"
        )
    if block_size <= 0 or block_size > MAX_UBO_BYTES:
        raise PackError(
            f"Shader '{shader_label}' UBO size {block_size} bytes violates (0, {MAX_UBO_BYTES}] limit"
        )

    types_map = reflect.get("types", {})
    ubo_type_id = ubo.get("type")
    if ubo_type_id not in types_map:
        raise PackError(f"Shader '{shader_label}' missing reflected type '{ubo_type_id}' for UBO")

    members = types_map[ubo_type_id].get("members", [])
    fields: list[dict[str, Any]] = []

    for member in members:
        m_name = member["name"]
        m_type = member["type"]
        m_offset = int(member["offset"])

        if m_type not in GLSL_TYPE_INFO:
            raise PackError(
                f"Shader '{shader_label}' UBO field '{m_name}' has unsupported type '{m_type}'"
            )

        norm_type, base_size = GLSL_TYPE_INFO[m_type]
        if "matrix_stride" in member and m_type.startswith("mat"):
            cols = int(m_type[3])
            m_size = int(member["matrix_stride"]) * cols
        else:
            m_size = base_size

        if "array" in member:
            arr_dims = member["array"]
            total_elems = 1
            for dim in arr_dims:
                total_elems *= int(dim)
            stride = int(member.get("array_stride", m_size))
            m_size = stride * total_elems

        if m_offset < 0 or m_offset + m_size > block_size:
            raise PackError(
                f"Shader '{shader_label}' UBO field '{m_name}' (offset={m_offset}, size={m_size}) "
                f"exceeds UBO block_size={block_size}"
            )

        field_entry: dict[str, Any] = {
            "name": m_name,
            "type": norm_type,
            "offset": m_offset,
            "size": m_size,
        }

        if m_name in SYSTEM_UNIFORMS:
            field_entry["system"] = True
        else:
            mapped_param: str | None = None
            if m_name in uniform_map:
                mapped_param = uniform_map[m_name]
                if mapped_param is not None and mapped_param not in param_names:
                    raise PackError(
                        f"Shader '{shader_label}' uniform_map maps '{m_name}' -> '{mapped_param}', "
                        f"which is not declared in params[]"
                    )
            elif not has_script:
                if m_name in param_names:
                    mapped_param = m_name
                elif m_name.startswith("u_") and m_name[2:] in param_names:
                    mapped_param = m_name[2:]
                else:
                    raise PackError(
                        f"Scriptless shader '{shader_label}' UBO field '{m_name}' does not match any "
                        f"system uniform or declared param (params: {sorted(param_names)})"
                    )
            else:
                # Script-driven shader: only bind param if explicitly mapped or exact match.
                if m_name in param_names:
                    mapped_param = m_name
                elif m_name.startswith("u_") and m_name[2:] in param_names:
                    mapped_param = m_name[2:]

            if mapped_param is not None:
                field_entry["param"] = mapped_param

        fields.append(field_entry)

    fields.sort(key=lambda f: f["offset"])

    return {
        "binding": ubo_binding,
        "size_bytes": block_size,
        "fields": fields,
    }


def validate_reflection_io_and_textures(
    reflect: dict[str, Any],
    declared_textures: list[dict[str, Any]] | None,
    shader_label: str,
) -> list[dict[str, Any]]:
    # Entry point check
    entry_points = reflect.get("entryPoints", [])
    if not any(ep.get("name") == "main" and ep.get("mode") == "frag" for ep in entry_points):
        raise PackError(
            f"Shader '{shader_label}' must declare fragment entry point 'void main()', "
            f"got entryPoints={entry_points}"
        )

    # Full-screen triangle contract: location 0 in vec2 v_uv, location 0 out vec4
    inputs = reflect.get("inputs", [])
    for inp in inputs:
        if int(inp.get("location", -1)) == 0 and inp.get("type") != "vec2":
            raise PackError(
                f"Shader '{shader_label}' location 0 input must be vec2 (v_uv), got {inp}"
            )
    if any(int(inp.get("location", -1)) != 0 for inp in inputs):
        raise PackError(
            f"Shader '{shader_label}' may only consume location 0 input (v_uv), got {inputs}"
        )

    outputs = reflect.get("outputs", [])
    if not any(int(o.get("location", -1)) == 0 and o.get("type") == "vec4" for o in outputs):
        raise PackError(
            f"Shader '{shader_label}' must declare location 0 vec4 output, got {outputs}"
        )

    # Reflected textures check (Gate C: <= 8 textures, set=0, binding in 1..N)
    reflected_textures = reflect.get("textures", [])
    if len(reflected_textures) > MAX_TEXTURES:
        raise PackError(
            f"Shader '{shader_label}' uses {len(reflected_textures)} textures, exceeding limit {MAX_TEXTURES}"
        )

    reflected_by_binding: dict[int, str] = {}
    for tex in reflected_textures:
        t_set = int(tex.get("set", 0))
        t_binding = int(tex.get("binding", -1))
        t_name = str(tex.get("name", ""))
        if t_set != 0:
            raise PackError(
                f"Shader '{shader_label}' texture '{t_name}' must use set = 0 (got set = {t_set})"
            )
        if t_binding < 1:
            raise PackError(
                f"Shader '{shader_label}' texture '{t_name}' must use binding >= 1 "
                f"(binding 0 is reserved for UBO; got binding = {t_binding})"
            )
        if t_binding in reflected_by_binding:
            raise PackError(
                f"Shader '{shader_label}' has duplicate texture binding {t_binding}"
            )
        reflected_by_binding[t_binding] = t_name

    # Verify declared textures match reflected bindings 1-to-1 when declared_textures is provided
    if declared_textures is not None:
        declared_by_binding: dict[int, dict[str, Any]] = {}
        for slot in declared_textures:
            b = int(slot["binding"])
            if b in declared_by_binding:
                raise PackError(f"Duplicate texture binding {b} in package.json")
            declared_by_binding[b] = slot

        if set(declared_by_binding.keys()) != set(reflected_by_binding.keys()):
            raise PackError(
                f"Shader '{shader_label}' texture binding mismatch between package.json "
                f"({sorted(declared_by_binding.keys())}) and GLSL reflection "
                f"({sorted(reflected_by_binding.keys())})"
            )
        for b, r_name in reflected_by_binding.items():
            d_name = declared_by_binding[b]["name"]
            if d_name != r_name:
                raise PackError(
                    f"Shader '{shader_label}' texture binding {b} name mismatch: "
                    f"package.json has '{d_name}', GLSL has '{r_name}'"
                )

    return reflected_textures


def verify_msl_contract(
    msl_text: str,
    entry_point: str,
    has_ubo: bool,
    reflected_textures: list[dict[str, Any]],
    shader_label: str,
) -> None:
    if f"fragment " not in msl_text or f" {entry_point}(" not in msl_text:
        raise PackError(
            f"Generated MSL for '{shader_label}' does not contain fragment entry point '{entry_point}'"
        )
    if has_ubo and "[[buffer(0)]]" not in msl_text:
        raise PackError(
            f"Generated MSL for '{shader_label}' missing expected UBO binding [[buffer(0)]]"
        )
    for tex in reflected_textures:
        b = int(tex["binding"])
        if f"[[texture({b})]]" not in msl_text or f"[[sampler({b})]]" not in msl_text:
            raise PackError(
                f"Generated MSL for '{shader_label}' missing 1:1 binding [[texture({b})]] / "
                f"[[sampler({b})]] for '{tex['name']}' (ensure --msl-decoration-binding is active)"
            )


# ---- Shader Compilation Pipeline ---------------------------------------------


def compile_shader(
    glsl_src_path: Path,
    shader_rel_stem: str,
    entry_point: str,
    work_dir: Path,
    param_names: set[str],
    uniform_map: dict[str, str | None],
    declared_textures: list[dict[str, Any]] | None,
    has_script: bool,
    shader_label: str,
    vulkan_target: str,
    spirv_target: str,
    msl_version: int,
    build_macos_lib: bool,
    build_ios_lib: bool,
    verbose: bool,
) -> tuple[dict[str, Any], dict[str, Any], dict[str, Path], dict[str, Any]]:
    """Run all 4 cross-platform gates for one GLSL fragment shader.

    Returns:
      (shader_manifest_entry, uniform_buffer_dict, output_files_map, diagnostics)
    """
    if not glsl_src_path.is_file():
        raise PackError(f"Shader source file not found: {glsl_src_path}")

    out_files: dict[str, Path] = {}
    spv_rel = f"{shader_rel_stem}.spv"
    msl_rel = f"{shader_rel_stem}.metal"

    spv_out = work_dir / spv_rel
    msl_out = work_dir / msl_rel
    spv_out.parent.mkdir(parents=True, exist_ok=True)

    # Gate (a): glslangValidator -> SPIR-V 1.3 (Vulkan 1.1)
    run_cmd(
        [
            "glslangValidator",
            "-V",
            "--target-env",
            vulkan_target,
            "--target-env",
            spirv_target,
            "-o",
            str(spv_out),
            str(glsl_src_path),
        ],
        verbose=verbose,
    )

    # Gate (b): spirv-val --target-env vulkan1.1
    run_cmd(
        ["spirv-val", "--target-env", vulkan_target, str(spv_out)],
        verbose=verbose,
    )

    # Gate (c): SPIR-V binary capability & extension whitelist
    spv_diag = inspect_spirv_binary(spv_out)

    # Gate (e): spirv-cross --reflect
    reflect_proc = run_cmd(
        ["spirv-cross", str(spv_out), "--reflect"],
        verbose=verbose,
    )
    reflect = json.loads(reflect_proc.stdout)

    reflected_textures = validate_reflection_io_and_textures(
        reflect, declared_textures, shader_label
    )
    uniform_buffer = build_uniform_buffer_from_reflection(
        reflect, param_names, uniform_map, has_script, shader_label
    )

    # Gate (d): spirv-cross -> MSL 2.3 with 1:1 decoration bindings & renamed entry point
    run_cmd(
        [
            "spirv-cross",
            str(spv_out),
            "--msl",
            "--msl-version",
            str(msl_version),
            "--msl-decoration-binding",
            "--rename-entry-point",
            "main",
            entry_point,
            "frag",
            "--output",
            str(msl_out),
        ],
        verbose=verbose,
    )

    msl_text = msl_out.read_text(encoding="utf-8")
    verify_msl_contract(
        msl_text,
        entry_point=entry_point,
        has_ubo=(uniform_buffer["size_bytes"] > 0),
        reflected_textures=reflected_textures,
        shader_label=shader_label,
    )

    out_files[spv_rel] = spv_out
    out_files[msl_rel] = msl_out

    shader_entry: dict[str, Any] = {
        "vulkan_spv": spv_rel,
    }

    # Gate (f): Optional precompiled macOS / iOS .metallib on macOS hosts
    if build_macos_lib:
        macos_lib_rel = f"{shader_rel_stem}.macos.metallib"
        macos_air = work_dir / f"{shader_rel_stem}.macos.air"
        macos_lib = work_dir / macos_lib_rel
        run_cmd(
            [
                "xcrun",
                "-sdk",
                "macosx",
                "metal",
                "-std=macos-metal2.3",
                "-mmacosx-version-min=11.0",
                "-c",
                str(msl_out),
                "-o",
                str(macos_air),
            ],
            verbose=verbose,
        )
        run_cmd(
            ["xcrun", "-sdk", "macosx", "metallib", str(macos_air), "-o", str(macos_lib)],
            verbose=verbose,
        )
        macos_air.unlink(missing_ok=True)
        shader_entry["metal_macos_lib"] = macos_lib_rel
        out_files[macos_lib_rel] = macos_lib

    if build_ios_lib:
        ios_lib_rel = f"{shader_rel_stem}.ios.metallib"
        ios_air = work_dir / f"{shader_rel_stem}.ios.air"
        ios_lib = work_dir / ios_lib_rel
        run_cmd(
            [
                "xcrun",
                "-sdk",
                "iphoneos",
                "metal",
                "-std=ios-metal2.3",
                "-mios-version-min=14.0",
                "-c",
                str(msl_out),
                "-o",
                str(ios_air),
            ],
            verbose=verbose,
        )
        run_cmd(
            ["xcrun", "-sdk", "iphoneos", "metallib", str(ios_air), "-o", str(ios_lib)],
            verbose=verbose,
        )
        ios_air.unlink(missing_ok=True)
        shader_entry["metal_ios_lib"] = ios_lib_rel
        out_files[ios_lib_rel] = ios_lib

    shader_entry["metal_msl"] = msl_rel
    shader_entry["entry_point"] = entry_point

    diag = {
        "shader": shader_label,
        "spirv": spv_diag,
        "ubo_bytes": uniform_buffer["size_bytes"],
        "textures": len(reflected_textures),
        "metallib_macos": build_macos_lib,
        "metallib_ios": build_ios_lib,
    }
    return shader_entry, uniform_buffer, out_files, diag


# ---- Package Normalization & Packing -----------------------------------------


def normalize_bounds_padding(raw_bp: Any) -> dict[str, float] | None:
    if raw_bp is None:
        return None
    max_pad = 2048.0
    if not isinstance(raw_bp, bool) and isinstance(raw_bp, (int, float)):
        val = float(raw_bp)
        if not (0.0 <= val <= max_pad):
            raise PackError(f"bounds_padding must be in [0.0, {max_pad}], got {raw_bp!r}")
        return {"top": val, "right": val, "bottom": val, "left": val}
    if isinstance(raw_bp, dict):
        allowed = {"top", "right", "bottom", "left"}
        unknown = set(raw_bp.keys()) - allowed
        if unknown:
            raise PackError(f"Unknown keys in bounds_padding: {sorted(unknown)}")
        out: dict[str, float] = {}
        for side in ("top", "right", "bottom", "left"):
            raw_v = raw_bp.get(side, 0.0)
            if raw_v is None:
                raw_v = 0.0
            if isinstance(raw_v, bool) or not isinstance(raw_v, (int, float)):
                raise PackError(f"bounds_padding.{side} must be a number, got {raw_v!r}")
            val = float(raw_v)
            if not (0.0 <= val <= max_pad):
                raise PackError(f"bounds_padding.{side} must be in [0.0, {max_pad}], got {raw_v!r}")
            out[side] = val
        return out
    raise PackError("bounds_padding must be a number or {top, right, bottom, left} object")


def normalize_params(raw_params: Any) -> list[dict[str, Any]]:
    if raw_params is None:
        return []
    if not isinstance(raw_params, list):
        raise PackError("'params' must be a JSON array")

    seen: set[str] = set()
    normalized: list[dict[str, Any]] = []
    for item in raw_params:
        if not isinstance(item, dict):
            raise PackError("Each entry in 'params' must be a JSON object")
        name = item.get("name")
        if not isinstance(name, str) or not name.strip():
            raise PackError("Param missing non-empty 'name'")
        if name in seen:
            raise PackError(f"Duplicate param name '{name}'")
        seen.add(name)

        raw_type = str(item.get("type", "")).strip().lower()
        if raw_type not in PARAM_TYPE_ALIASES:
            raise PackError(f"Param '{name}' has unsupported type '{item.get('type')}'")
        norm_type = PARAM_TYPE_ALIASES[raw_type]

        if "default" not in item:
            raise PackError(f"Param '{name}' missing 'default' value")

        out_param: dict[str, Any] = {
            "name": name,
            "type": norm_type,
            "default": item["default"],
        }
        if "min" in item:
            out_param["min"] = item["min"]
        if "max" in item:
            out_param["max"] = item["max"]
        out_param["animatable"] = bool(item.get("animatable", True))
        normalized.append(out_param)

    return normalized


def normalize_textures(raw_textures: Any, src_dir: Path) -> list[dict[str, Any]]:
    if raw_textures is None:
        return []
    if not isinstance(raw_textures, list):
        raise PackError("'textures' must be a JSON array")

    normalized: list[dict[str, Any]] = []
    seen_bindings: set[int] = set()
    seen_names: set[str] = set()
    for item in raw_textures:
        if not isinstance(item, dict):
            raise PackError("Each entry in 'textures' must be a JSON object")
        binding = item.get("binding")
        if isinstance(binding, bool) or not isinstance(binding, int) or binding < 1 or binding > MAX_TEXTURES:
            raise PackError(
                f"Texture binding must be integer in [1, {MAX_TEXTURES}], got {binding!r}"
            )
        if binding in seen_bindings:
            raise PackError(f"Duplicate texture binding {binding}")
        seen_bindings.add(binding)

        name = item.get("name")
        if not isinstance(name, str) or not name.strip():
            raise PackError(f"Texture binding {binding} missing non-empty 'name'")
        if name in seen_names:
            raise PackError(f"Duplicate texture name '{name}'")
        seen_names.add(name)

        source = item.get("source")
        if source not in VALID_TEX_SOURCES:
            raise PackError(
                f"Texture '{name}' has invalid source '{source}'; expected one of {sorted(VALID_TEX_SOURCES)}"
            )

        tex_filter = item.get("filter", "linear")
        if tex_filter not in VALID_TEX_FILTERS:
            raise PackError(f"Texture '{name}' has invalid filter '{tex_filter}'")

        tex_address = item.get("address", "clamp")
        if tex_address not in VALID_TEX_ADDRESSES:
            raise PackError(f"Texture '{name}' has invalid address '{tex_address}'")

        out_tex: dict[str, Any] = {
            "binding": binding,
            "name": name,
            "source": source,
        }

        if source == "package_asset":
            rel_path = normalize_rel_path(item.get("path", ""), f"textures['{name}'].path")
            asset_full = src_dir / rel_path
            if not asset_full.is_file():
                raise PackError(f"Texture '{name}' package_asset not found: {asset_full}")
            color_mode = item.get("color_mode", "data")
            if color_mode not in VALID_TEX_COLOR_MODES:
                raise PackError(f"Texture '{name}' has invalid color_mode '{color_mode}'")
            out_tex["path"] = rel_path
            out_tex["color_mode"] = color_mode
        elif source == "builtin":
            if "path" in item and item["path"] is not None:
                if not isinstance(item["path"], str) or not item["path"].strip():
                    raise PackError(f"Texture '{name}' builtin path must be a non-empty string")
                builtin_path = item["path"].strip()
                if builtin_path not in VALID_BUILTIN_TEXTURE_PATHS:
                    raise PackError(
                        f"Texture '{name}' has invalid builtin path '{builtin_path}'; "
                        f"expected one of {sorted(VALID_BUILTIN_TEXTURE_PATHS)}"
                    )
                out_tex["path"] = builtin_path

        out_tex["filter"] = tex_filter
        out_tex["address"] = tex_address
        normalized.append(out_tex)

    normalized.sort(key=lambda t: t["binding"])
    return normalized


def parse_shader_spec(spec: Any, default_glsl: str = "shaders/main.frag") -> tuple[str, str, dict[str, str | None], list[dict[str, Any]] | None]:
    if spec is None:
        return default_glsl, "frag_main", {}, None
    if isinstance(spec, str):
        return normalize_rel_path(spec, "shader path"), "frag_main", {}, None
    if isinstance(spec, dict):
        glsl_rel = normalize_rel_path(spec.get("glsl", default_glsl), "shader.glsl")
        entry_point = str(spec.get("entry_point", "frag_main")).strip()
        if not entry_point or not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", entry_point):
            raise PackError(f"Invalid shader entry_point '{entry_point}'")
        u_map = spec.get("uniform_map", {})
        if not isinstance(u_map, dict):
            raise PackError("shader.uniform_map must be an object")
        raw_tex = spec.get("textures")
        return glsl_rel, entry_point, u_map, raw_tex
    raise PackError(f"Invalid shader specification: {spec!r}")


def pack_package(
    src_dir: Path,
    output_zip: Path | None,
    unpacked_dir: Path | None,
    vulkan_target: str = "vulkan1.1",
    spirv_target: str = "spirv1.3",
    msl_version: int = 20300,
    no_metallib: bool = False,
    require_metallib: bool = False,
    verbose: bool = False,
) -> dict[str, Any]:
    require_tool("glslangValidator")
    require_tool("spirv-val")
    require_tool("spirv-cross")

    if not src_dir.is_dir():
        raise PackError(f"Source directory not found: {src_dir}")

    pkg_json_path = src_dir / "package.json"
    if not pkg_json_path.is_file():
        raise PackError(f"Source package missing package.json: {pkg_json_path}")

    pkg_cfg = json.loads(pkg_json_path.read_text(encoding="utf-8"))
    if not isinstance(pkg_cfg, dict):
        raise PackError("package.json root must be a JSON object")

    schema_version = pkg_cfg.get("schema_version", 1)
    if schema_version != 1:
        raise PackError(f"Unsupported schema_version: {schema_version} (expected 1)")

    pkg_id = pkg_cfg.get("id")
    if not isinstance(pkg_id, str) or not pkg_id.strip():
        raise PackError("package.json missing non-empty 'id'")

    pkg_version = pkg_cfg.get("version")
    if not isinstance(pkg_version, str) or not pkg_version.strip():
        raise PackError("package.json missing non-empty 'version'")

    pkg_kind = pkg_cfg.get("kind")
    if pkg_kind not in VALID_KINDS:
        raise PackError(f"package.json invalid 'kind': {pkg_kind!r}; expected one of {sorted(VALID_KINDS)}")

    build_macos_lib = False
    build_ios_lib = False
    if not no_metallib:
        build_macos_lib = has_apple_metal_sdk("macosx")
        build_ios_lib = has_apple_metal_sdk("iphoneos")
        if require_metallib and not (build_macos_lib and build_ios_lib):
            raise PackError(
                f"--require-metallib set, but Apple Metal SDK availability is "
                f"macosx={build_macos_lib}, iphoneos={build_ios_lib}"
            )

    params = normalize_params(pkg_cfg.get("params", []))
    param_names = {p["name"] for p in params}
    textures = normalize_textures(pkg_cfg.get("textures", []), src_dir)
    bounds_padding = normalize_bounds_padding(pkg_cfg.get("bounds_padding"))

    # Optional Lua script block (Phase 4)
    script_manifest: dict[str, Any] | None = None
    script_src_file: tuple[str, Path] | None = None
    if "script" in pkg_cfg and pkg_cfg["script"] is not None:
        raw_script = pkg_cfg["script"]
        if not isinstance(raw_script, dict):
            raise PackError("'script' in package.json must be a JSON object")
        engine = str(raw_script.get("engine", "lua54"))
        if engine != "lua54":
            raise PackError(f"Unsupported script engine '{engine}' (expected 'lua54')")
        script_entry = normalize_rel_path(raw_script.get("entry", "scripts/eval.lua"), "script.entry")
        script_func = str(raw_script.get("function", "eval")).strip()
        if not script_func:
            raise PackError("script.function must be non-empty")
        script_path = src_dir / script_entry
        if not script_path.is_file():
            raise PackError(f"Declared script file not found: {script_path}")
        script_manifest = {
            "engine": engine,
            "entry": script_entry,
            "function": script_func,
        }
        script_src_file = (script_entry, script_path)

    has_script = script_manifest is not None
    top_uniform_map = pkg_cfg.get("uniform_map", {})
    if not isinstance(top_uniform_map, dict):
        raise PackError("'uniform_map' must be a JSON object")

    packed_files: dict[str, Path] = {}
    diagnostics: list[dict[str, Any]] = []

    with tempfile.TemporaryDirectory(prefix="pack_yafx_") as tmp_str:
        work_dir = Path(tmp_str)

        manifest: dict[str, Any] = {
            "schema_version": 1,
            "id": pkg_id,
            "version": pkg_version,
            "kind": pkg_kind,
        }
        if bounds_padding is not None:
            manifest["bounds_padding"] = bounds_padding

        has_multi_shaders = "shaders" in pkg_cfg and pkg_cfg["shaders"] is not None
        shaders_manifest: dict[str, Any] = {}
        entry_shader_manifest: dict[str, Any] | None = None
        entry_uniform_buffer: dict[str, Any] | None = None

        def run_compile(
            glsl_rel: str,
            entry_point: str,
            shader_umap: dict[str, str | None],
            declared_textures: list[dict[str, Any]] | None,
            shader_label: str,
        ) -> tuple[dict[str, Any], dict[str, Any], dict[str, Path], dict[str, Any]]:
            merged_umap = {**top_uniform_map, **shader_umap}
            stem = str(Path(glsl_rel).with_suffix("")).replace("\\", "/")
            return compile_shader(
                glsl_src_path=src_dir / glsl_rel,
                shader_rel_stem=stem,
                entry_point=entry_point,
                work_dir=work_dir,
                param_names=param_names,
                uniform_map=merged_umap,
                declared_textures=declared_textures,
                has_script=has_script,
                shader_label=shader_label,
                vulkan_target=vulkan_target,
                spirv_target=spirv_target,
                msl_version=msl_version,
                build_macos_lib=build_macos_lib,
                build_ios_lib=build_ios_lib,
                verbose=verbose,
            )

        if has_multi_shaders:
            raw_shaders = pkg_cfg["shaders"]
            if not isinstance(raw_shaders, dict) or not raw_shaders:
                raise PackError("'shaders' must be a non-empty JSON object mapping shader names to specs")
            seen_shader_stems: set[str] = set()
            for shader_name, spec in raw_shaders.items():
                if not re.match(r"^[A-Za-z_][A-Za-z0-9_\-]*$", shader_name):
                    raise PackError(f"Invalid shader name '{shader_name}'")
                glsl_rel, ep, s_umap, s_raw_tex = parse_shader_spec(spec, f"shaders/{shader_name}.frag")
                stem = str(Path(glsl_rel).with_suffix("")).replace("\\", "/")
                if stem in seen_shader_stems:
                    raise PackError(
                        f"Duplicate shader output stem '{stem}' (shader '{shader_name}' conflicts with another shader)"
                    )
                seen_shader_stems.add(stem)
                s_textures = (
                    normalize_textures(s_raw_tex, src_dir) if s_raw_tex is not None else None
                )
                effective_textures = (
                    s_textures if s_textures is not None else (textures if textures else None)
                )
                s_entry, s_ubo, s_files, s_diag = run_compile(
                    glsl_rel, ep, s_umap, effective_textures, shader_name
                )
                if s_textures is None and not textures and s_diag["textures"] > 0:
                    raise PackError(
                        f"Shader '{shader_name}' uses {s_diag['textures']} texture(s) in GLSL "
                        f"but declares neither per-shader nor top-level 'textures'"
                    )
                s_entry_full = dict(s_entry)
                if s_textures is not None:
                    s_entry_full["textures"] = s_textures
                s_entry_full["uniform_buffer"] = s_ubo
                shaders_manifest[shader_name] = s_entry_full
                packed_files.update(s_files)
                diagnostics.append(s_diag)

            # Optional entry_shader pointing to one of the named shaders or its own GLSL
            raw_entry = pkg_cfg.get("entry_shader")
            if isinstance(raw_entry, str) and raw_entry in shaders_manifest:
                ref = shaders_manifest[raw_entry]
                entry_shader_manifest = {
                    k: ref[k]
                    for k in ("vulkan_spv", "metal_macos_lib", "metal_ios_lib", "metal_msl", "entry_point")
                    if k in ref
                }
                entry_uniform_buffer = ref["uniform_buffer"]
                if pkg_cfg.get("textures") is None and "textures" in ref:
                    textures = list(ref["textures"])
                elif "textures" in ref and ref["textures"] != textures:
                    entry_shader_manifest["textures"] = list(ref["textures"])
            elif raw_entry is not None:
                glsl_rel, ep, s_umap, _ = parse_shader_spec(raw_entry)
                entry_shader_manifest, entry_uniform_buffer, s_files, s_diag = run_compile(
                    glsl_rel, ep, s_umap, textures if textures else None, "entry_shader"
                )
                packed_files.update(s_files)
                diagnostics.append(s_diag)
        else:
            # Standard single-shader package
            glsl_rel, ep, s_umap, _ = parse_shader_spec(pkg_cfg.get("entry_shader"))
            entry_shader_manifest, entry_uniform_buffer, s_files, s_diag = run_compile(
                glsl_rel, ep, s_umap, textures, "entry_shader"
            )
            packed_files.update(s_files)
            diagnostics.append(s_diag)

        if entry_shader_manifest is not None:
            manifest["entry_shader"] = entry_shader_manifest
        if shaders_manifest:
            manifest["shaders"] = shaders_manifest
        if script_manifest is not None:
            manifest["script"] = script_manifest
        manifest["params"] = params
        manifest["textures"] = textures
        if entry_uniform_buffer is not None:
            manifest["uniform_buffer"] = entry_uniform_buffer

        # Collect assets (all referenced top-level & per-shader package_assets + any files under assets/)
        assets_dir = src_dir / "assets"
        if assets_dir.is_dir():
            for file_path in sorted(assets_dir.rglob("*")):
                if file_path.is_file() and not file_path.name.startswith("."):
                    rel = file_path.relative_to(src_dir).as_posix()
                    packed_files[rel] = file_path
        all_declared_textures = list(textures)
        for s_entry_full in shaders_manifest.values():
            all_declared_textures.extend(s_entry_full.get("textures", []))
        for tex in all_declared_textures:
            if tex.get("source") == "package_asset":
                rel = tex["path"]
                packed_files[rel] = src_dir / rel

        if script_src_file is not None:
            packed_files[script_src_file[0]] = script_src_file[1]

        # Serialize normalized manifest.json
        manifest_bytes = (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
        manifest_tmp = work_dir / "manifest.json"
        manifest_tmp.write_bytes(manifest_bytes)
        packed_files["manifest.json"] = manifest_tmp

        # Write deterministic .yafx ZIP archive
        if output_zip is not None:
            output_zip.parent.mkdir(parents=True, exist_ok=True)
            with zipfile.ZipFile(output_zip, mode="w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
                for arcname in sorted(packed_files.keys()):
                    info = zipfile.ZipInfo(filename=arcname, date_time=DETERMINISTIC_ZIP_TIME)
                    info.compress_type = zipfile.ZIP_DEFLATED
                    info.external_attr = 0o644 << 16
                    zf.writestr(info, packed_files[arcname].read_bytes())

        # Optionally emit unpacked directory
        if unpacked_dir is not None:
            if unpacked_dir.exists():
                shutil.rmtree(unpacked_dir)
            unpacked_dir.mkdir(parents=True, exist_ok=True)
            for arcname in sorted(packed_files.keys()):
                dest = unpacked_dir / arcname
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(packed_files[arcname], dest)

    return {
        "manifest": manifest,
        "files": sorted(packed_files.keys()),
        "diagnostics": diagnostics,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Compile shaders and pack a YACut .yafx effect package."
    )
    parser.add_argument("src_dir", type=Path, help="Source package directory containing package.json")
    parser.add_argument("-o", "--output", type=Path, default=None, help="Output .yafx ZIP archive path")
    parser.add_argument(
        "--unpacked-dir",
        type=Path,
        default=None,
        help="Optional directory to also write unpacked package contents",
    )
    parser.add_argument(
        "--vulkan-target",
        default="vulkan1.1",
        help="Vulkan target environment for glslangValidator/spirv-val (default: vulkan1.1)",
    )
    parser.add_argument(
        "--spirv-target",
        default="spirv1.3",
        help="SPIR-V target version for glslangValidator (default: spirv1.3)",
    )
    parser.add_argument(
        "--msl-version",
        type=int,
        default=20300,
        help="MSL version for spirv-cross (default: 20300 = MSL 2.3)",
    )
    parser.add_argument(
        "--no-metallib",
        action="store_true",
        help="Skip compiling .macos.metallib / .ios.metallib even on macOS",
    )
    parser.add_argument(
        "--require-metallib",
        action="store_true",
        help="Fail if macOS or iOS Metal SDK compilers are unavailable",
    )
    parser.add_argument("-v", "--verbose", action="store_true", help="Print commands and diagnostics")
    args = parser.parse_args(argv)

    if args.output is None and args.unpacked_dir is None:
        parser.error("At least one of --output (-o) or --unpacked-dir must be specified")

    try:
        result = pack_package(
            src_dir=args.src_dir,
            output_zip=args.output,
            unpacked_dir=args.unpacked_dir,
            vulkan_target=args.vulkan_target,
            spirv_target=args.spirv_target,
            msl_version=args.msl_version,
            no_metallib=args.no_metallib,
            require_metallib=args.require_metallib,
            verbose=args.verbose,
        )
    except PackError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    if args.verbose:
        print(json.dumps(result["diagnostics"], indent=2), file=sys.stderr)

    targets = []
    if args.output is not None:
        targets.append(f"zip={args.output}")
    if args.unpacked_dir is not None:
        targets.append(f"unpacked={args.unpacked_dir}")
    print(
        f"Packed {result['manifest']['id']} v{result['manifest']['version']} "
        f"({len(result['files'])} files) -> {', '.join(targets)}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
