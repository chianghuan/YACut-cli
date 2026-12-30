// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/effect_package.hpp"

#include <miniz.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/effect/sha256.hpp"
#include "yacut/effect/spirv_validator.hpp"

namespace yacut::effect {
namespace {

using core::ErrorCode;

constexpr std::uint64_t kMaxSingleFileBytes = 64ULL * 1024ULL * 1024ULL;          // 64 MB
constexpr std::uint64_t kMaxScriptFileBytes = 1ULL * 1024ULL * 1024ULL;           // 1 MiB
constexpr std::uint64_t kMaxTotalUncompressedBytes = 128ULL * 1024ULL * 1024ULL;  // 128 MB

std::string bytes_to_string(std::span<const std::byte> bytes) {
  if (bytes.empty()) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::vector<std::byte> string_to_bytes_vec(std::string_view text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

std::span<const std::byte> string_as_bytes(const std::string& text) noexcept {
  if (text.empty()) {
    return {};
  }
  return std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size());
}

void push_pkg_diag(std::vector<ShaderCompileDiagnostic>* diagnostics, std::string shader_name,
                   int line, int column, std::string message) {
  if (diagnostics == nullptr) {
    return;
  }
  diagnostics->push_back(ShaderCompileDiagnostic{
      .shader_name = std::move(shader_name),
      .line = line,
      .column = column,
      .message = std::move(message),
  });
}

int extract_lua_error_line(std::string_view err_msg) noexcept {
  // Lua chunk error format: `<chunk_name>:<line>: <msg>`
  const std::size_t c1 = err_msg.find(':');
  if (c1 == std::string_view::npos) {
    return 0;
  }
  const std::size_t c2 = err_msg.find(':', c1 + 1U);
  if (c2 == std::string_view::npos || c2 <= c1 + 1U) {
    return 0;
  }
  int line = 0;
  for (std::size_t i = c1 + 1U; i < c2; ++i) {
    const char ch = err_msg[i];
    if (ch < '0' || ch > '9') {
      return 0;
    }
    line = line * 10 + (ch - '0');
  }
  return line;
}

core::Expected<std::vector<std::byte>> read_regular_file_bytes(const std::filesystem::path& path,
                                                               std::uint64_t max_bytes,
                                                               bool allow_empty = true) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return ErrorCode::container_open_failed;
  }
  const auto file_size = std::filesystem::file_size(path, ec);
  if (ec || file_size > max_bytes || (!allow_empty && file_size == 0U)) {
    return ErrorCode::container_read_failed;
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return ErrorCode::container_open_failed;
  }
  std::vector<std::byte> bytes(static_cast<std::size_t>(file_size));
  if (file_size > 0U) {
    ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(file_size));
    if (!ifs || static_cast<std::uint64_t>(ifs.gcount()) != file_size) {
      return ErrorCode::container_read_failed;
    }
  }
  return bytes;
}

class ScopedZipReader {
 public:
  ScopedZipReader() noexcept = default;
  ScopedZipReader(const ScopedZipReader&) = delete;
  ScopedZipReader& operator=(const ScopedZipReader&) = delete;

  ~ScopedZipReader() {
    if (open_) {
      mz_zip_reader_end(&archive_);
      open_ = false;
    }
  }

  bool init_mem(std::span<const std::byte> zip_bytes) noexcept {
    if (open_ || zip_bytes.empty()) {
      return false;
    }
    if (mz_zip_reader_init_mem(&archive_, zip_bytes.data(), zip_bytes.size(), 0) == 0) {
      return false;
    }
    open_ = true;
    return true;
  }

  mz_zip_archive* get() noexcept { return &archive_; }

 private:
  mz_zip_archive archive_{};
  bool open_ = false;
};

class IPackageFileReader {
 public:
  virtual ~IPackageFileReader() = default;
  virtual core::Expected<std::vector<std::byte>> read_file(std::string_view rel_path) const = 0;
  virtual std::vector<std::string> list_discoverable_assets() const { return {}; }
};

bool has_svg_extension_icase(std::string_view path) noexcept {
  if (path.size() < 4U) {
    return false;
  }
  const char* tail = path.data() + (path.size() - 4U);
  return tail[0] == '.' &&
         std::tolower(static_cast<unsigned char>(tail[1])) == 's' &&
         std::tolower(static_cast<unsigned char>(tail[2])) == 'v' &&
         std::tolower(static_cast<unsigned char>(tail[3])) == 'g';
}

class DirectoryFileReader final : public IPackageFileReader {
 public:
  explicit DirectoryFileReader(std::filesystem::path canonical_root)
      : canonical_root_(std::move(canonical_root)) {}

  core::Expected<std::vector<std::byte>> read_file(std::string_view rel_path) const override {
    if (!is_safe_relative_package_path(rel_path)) {
      return ErrorCode::invalid_argument;
    }
    std::error_code ec;
    const std::filesystem::path candidate = canonical_root_ / std::filesystem::path(rel_path);
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) {
      return ErrorCode::container_open_failed;
    }
    // 防止符号链接逃逸出包根目录。
    auto root_it = canonical_root_.begin();
    auto res_it = resolved.begin();
    for (; root_it != canonical_root_.end(); ++root_it, ++res_it) {
      if (res_it == resolved.end() || *res_it != *root_it) {
        return ErrorCode::invalid_argument;
      }
    }
    return read_regular_file_bytes(resolved, kMaxSingleFileBytes, /*allow_empty=*/true);
  }

  std::vector<std::string> list_discoverable_assets() const override {
    std::vector<std::string> out;
    std::error_code ec;
    auto scan_subdir = [&](const char* sub_name) {
      const std::filesystem::path sub_dir = canonical_root_ / sub_name;
      if (!std::filesystem::is_directory(sub_dir, ec) || ec) {
        ec.clear();
        return;
      }
      for (const auto& entry : std::filesystem::recursive_directory_iterator(sub_dir, ec)) {
        if (ec) {
          ec.clear();
          break;
        }
        const std::string fname = entry.path().filename().generic_string();
        if (fname.empty() || fname.front() == '.') {
          continue;
        }
        if (!entry.is_regular_file(ec) && !entry.is_symlink(ec)) {
          ec.clear();
          continue;
        }
        ec.clear();
        const std::string rel =
            std::filesystem::relative(entry.path(), canonical_root_, ec).generic_string();
        if (!ec && is_safe_relative_package_path(rel)) {
          out.push_back(rel);
        }
        ec.clear();
      }
    };
    scan_subdir("assets");
    scan_subdir("svgs");

    for (const auto& entry : std::filesystem::directory_iterator(canonical_root_, ec)) {
      if (ec) {
        ec.clear();
        break;
      }
      const std::string fname = entry.path().filename().generic_string();
      if (fname.empty() || fname.front() == '.' || !has_svg_extension_icase(fname)) {
        continue;
      }
      if (!entry.is_regular_file(ec) && !entry.is_symlink(ec)) {
        ec.clear();
        continue;
      }
      ec.clear();
      if (is_safe_relative_package_path(fname)) {
        out.push_back(fname);
      }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }

 private:
  std::filesystem::path canonical_root_;
};

class ZipMemoryReader final : public IPackageFileReader {
 public:
  explicit ZipMemoryReader(std::unordered_map<std::string, std::vector<std::byte>> entries,
                           std::vector<std::string> explicit_assets = {})
      : entries_(std::move(entries)), explicit_assets_(std::move(explicit_assets)) {}

  core::Expected<std::vector<std::byte>> read_file(std::string_view rel_path) const override {
    if (!is_safe_relative_package_path(rel_path)) {
      return ErrorCode::invalid_argument;
    }
    const auto it = entries_.find(std::string(rel_path));
    if (it == entries_.end()) {
      return ErrorCode::container_open_failed;
    }
    return it->second;
  }

  std::vector<std::string> list_discoverable_assets() const override {
    std::vector<std::string> out = explicit_assets_;
    for (const auto& [rel, _] : entries_) {
      if (rel.starts_with("assets/") || rel.starts_with("svgs/") || has_svg_extension_icase(rel)) {
        out.push_back(rel);
      }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }

 private:
  std::unordered_map<std::string, std::vector<std::byte>> entries_;
  std::vector<std::string> explicit_assets_;
};

void hash_u64_le(Sha256& hasher, std::uint64_t v) noexcept {
  std::byte buf[8]{};
  for (int i = 0; i < 8; ++i) {
    buf[i] = static_cast<std::byte>((v >> static_cast<unsigned>(i * 8)) & 0xFFU);
  }
  hasher.update(std::span<const std::byte>(buf, 8U));
}

bool has_ubo_texture_collision(const UniformBufferLayout& ubo,
                               const std::vector<EffectTextureSlot>& slots) noexcept {
  if (ubo.size_bytes == 0U) {
    return false;
  }
  for (const EffectTextureSlot& slot : slots) {
    if (slot.binding == ubo.binding) {
      return true;
    }
  }
  return false;
}

bool has_precompiled_fast_path(const EffectShaderEntry& entry,
                               std::uint32_t ubo_size_bytes) noexcept {
  if (entry.glsl.empty() && entry.glsl_source.empty()) {
    return true;
  }
  if (entry.vulkan_spv.empty() || ubo_size_bytes == 0U) {
    return false;
  }
#if defined(__APPLE__) && (!defined(YACUT_HAS_SPIRV_CROSS_MSL) || YACUT_HAS_SPIRV_CROSS_MSL)
  bool has_metal = !entry.metal_msl.empty();
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
  // iOS Simulator 仅支持 metal_msl。
#elif defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
  has_metal = has_metal || !entry.metal_ios_lib.empty();
#else
  has_metal = has_metal || !entry.metal_macos_lib.empty();
#endif
  return has_metal;
#else
  // 非 Apple 平台（Vulkan）仅需预编译 vulkan_spv 与非空 UBO 布局即可走 0ms 快路径。
  return true;
#endif
}

std::unordered_map<std::string, std::string> build_merged_uniform_map(
    const EffectManifest& manifest, const EffectShaderEntry& entry) {
  std::unordered_map<std::string, std::string> merged;
  for (const auto& [k, v] : manifest.uniform_map) {
    merged[k] = v;
  }
  for (const auto& [k, v] : entry.uniform_map) {
    merged[k] = v;
  }
  return merged;
}

core::Expected<ShaderArtifact> load_precompiled_shader_artifact(
    const EffectShaderEntry& entry, const IPackageFileReader& reader, std::uint32_t ubo_size_bytes,
    std::uint32_t texture_count, std::string_view shader_label,
    std::vector<ShaderCompileDiagnostic>* diagnostics) {
  if (ubo_size_bytes > kMaxUboSizeBytes || texture_count > kMaxTextureBindings) {
    push_pkg_diag(diagnostics, std::string(shader_label), 0, 0,
                  "Shader resource quota exceeded (UBO <= 16384 B, textures <= 8)");
    return ErrorCode::unsupported_format;
  }

  ShaderArtifact artifact;
  artifact.entry_point = entry.entry_point;

  auto load_opt_bytes = [&](const std::string& path,
                            std::vector<std::byte>& dst) -> core::Status {
    if (path.empty()) {
      return {};
    }
    auto bytes = reader.read_file(path);
    if (!bytes) {
      push_pkg_diag(diagnostics, std::string(shader_label), 0, 0,
                    "Failed to read shader artifact '" + path + "'");
      return bytes.error();
    }
    dst = std::move(bytes.value());
    return {};
  };

  if (!entry.vulkan_spv.empty()) {
    const core::Status st = load_opt_bytes(entry.vulkan_spv, artifact.vulkan_spv);
    if (!st.ok()) {
      return st.error();
    }
    std::string gate_err;
    const core::Status gate =
        validate_spirv_binary(artifact.vulkan_spv, ubo_size_bytes, texture_count, &gate_err);
    if (!gate.ok()) {
      push_pkg_diag(diagnostics, std::string(shader_label), 0, 0, std::move(gate_err));
      return gate.error();
    }
  }

  if (const core::Status st = load_opt_bytes(entry.metal_macos_lib, artifact.metal_macos_lib);
      !st.ok()) {
    return st.error();
  }
  if (const core::Status st = load_opt_bytes(entry.metal_ios_lib, artifact.metal_ios_lib);
      !st.ok()) {
    return st.error();
  }
  if (!entry.metal_msl.empty()) {
    auto bytes = reader.read_file(entry.metal_msl);
    if (!bytes) {
      push_pkg_diag(diagnostics, std::string(shader_label), 0, 0,
                    "Failed to read Metal shader '" + entry.metal_msl + "'");
      return bytes.error();
    }
    artifact.metal_msl = bytes_to_string(bytes.value());
  }

  return artifact;
}

void collect_shader_hash_views(
    std::string_view shader_key, const EffectShaderEntry& entry, const ShaderArtifact& artifact,
    const std::unordered_map<std::string, std::vector<std::byte>>& glsl_file_cache,
    std::map<std::string, std::span<const std::byte>>& views) {
  if (!entry.vulkan_spv.empty()) {
    views.emplace(entry.vulkan_spv, std::span<const std::byte>(artifact.vulkan_spv));
  }
  if (!entry.metal_macos_lib.empty()) {
    views.emplace(entry.metal_macos_lib, std::span<const std::byte>(artifact.metal_macos_lib));
  }
  if (!entry.metal_ios_lib.empty()) {
    views.emplace(entry.metal_ios_lib, std::span<const std::byte>(artifact.metal_ios_lib));
  }
  if (!entry.metal_msl.empty()) {
    views.emplace(entry.metal_msl, string_as_bytes(artifact.metal_msl));
  }
  if (!entry.glsl.empty()) {
    const auto it = glsl_file_cache.find(entry.glsl);
    if (it != glsl_file_cache.end()) {
      views.emplace(entry.glsl, std::span<const std::byte>(it->second));
    }
  }
  if (!entry.glsl_source.empty()) {
    views.emplace("__inline_glsl__:" + std::string(shader_key),
                  string_as_bytes(entry.glsl_source));
  }
}

std::string compute_canonical_package_sha256(
    std::string_view manifest_key, std::span<const std::byte> raw_manifest_bytes,
    const EffectPackage& pkg,
    const std::unordered_map<std::string, std::vector<std::byte>>& glsl_file_cache) {
  std::map<std::string, std::span<const std::byte>> hash_views;
  hash_views.emplace(std::string(manifest_key), raw_manifest_bytes);
  if (!pkg.manifest.entry_shader.empty()) {
    collect_shader_hash_views("entry_shader", pkg.manifest.entry_shader, pkg.entry_shader,
                              glsl_file_cache, hash_views);
  }
  for (const auto& [shader_name, shader_entry] : pkg.manifest.shaders) {
    const auto it = pkg.shaders.find(shader_name);
    if (it != pkg.shaders.end()) {
      collect_shader_hash_views(shader_name, shader_entry, it->second, glsl_file_cache, hash_views);
    }
  }
  for (const auto& [asset_path, asset_bytes] : pkg.assets) {
    hash_views.emplace(asset_path, std::span<const std::byte>(asset_bytes));
  }
  if (pkg.manifest.script.has_value()) {
    hash_views.emplace(pkg.manifest.script->entry, string_as_bytes(pkg.script_source));
  }

  Sha256 hasher;
  for (const auto& [rel_path, content] : hash_views) {
    hasher.update(rel_path);
    const std::byte sep = std::byte{0};
    hasher.update(std::span<const std::byte>(&sep, 1U));
    hash_u64_le(hasher, static_cast<std::uint64_t>(content.size()));
    hasher.update(content);
  }
  return hasher.finalize_hex();
}

core::Expected<EffectPackage> assemble_package(
    const IPackageFileReader& reader, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  std::string manifest_filename = "manifest.json";
  bool is_package_json = false;
  auto manifest_bytes = reader.read_file("manifest.json");
  if (!manifest_bytes && manifest_bytes.error() == ErrorCode::container_open_failed) {
    auto pkg_json_bytes = reader.read_file("package.json");
    if (pkg_json_bytes) {
      manifest_bytes = std::move(pkg_json_bytes);
      manifest_filename = "package.json";
      is_package_json = true;
    }
  }
  if (!manifest_bytes) {
    push_pkg_diag(diagnostics, "manifest.json", 0, 0,
                  "Package missing manifest.json (and fallback package.json)");
    return manifest_bytes.error();
  }

  const std::string_view manifest_text =
      manifest_bytes.value().empty()
          ? std::string_view{}
          : std::string_view(reinterpret_cast<const char*>(manifest_bytes.value().data()),
                             manifest_bytes.value().size());

  std::vector<std::string> warnings;
  auto parsed_manifest = is_package_json ? parse_effect_package_json(manifest_text, &warnings)
                                         : parse_effect_manifest(manifest_text, &warnings);
  if (!parsed_manifest) {
    push_pkg_diag(diagnostics, manifest_filename, 0, 0, "Invalid effect manifest schema");
    return parsed_manifest.error();
  }

  EffectPackage pkg;
  pkg.manifest = std::move(parsed_manifest.value());
  pkg.warnings = std::move(warnings);

  // package.json 简写兼容：若声明了 script 但省略了 entry_shader/shaders，且包内实际存在 shaders/main.frag，
  // 自动补齐默认 entry_shader；若不存在 shaders/main.frag 则按纯 Lua CanvasPass 包处理。
  if (is_package_json && pkg.manifest.entry_shader.empty() && pkg.manifest.shaders.empty() &&
      pkg.manifest.script.has_value()) {
    if (reader.read_file("shaders/main.frag").has_value()) {
      pkg.manifest.entry_shader.glsl = "shaders/main.frag";
    }
  }

  std::unordered_map<std::string, std::vector<std::byte>> glsl_file_cache;
  auto read_glsl_file_cached = [&](const std::string& rel_path,
                                   std::string_view shader_label) -> core::Expected<std::string> {
    if (const auto hit = glsl_file_cache.find(rel_path); hit != glsl_file_cache.end()) {
      return bytes_to_string(hit->second);
    }
    auto bytes = reader.read_file(rel_path);
    if (!bytes) {
      push_pkg_diag(diagnostics, std::string(shader_label), 0, 0,
                    "Shader source file not found: '" + rel_path + "'");
      return bytes.error();
    }
    const std::string text = bytes_to_string(bytes.value());
    glsl_file_cache.emplace(rel_path, std::move(bytes.value()));
    return text;
  };

  auto compile_or_load_entry =
      [&](EffectShaderEntry& shader_entry, std::string_view shader_key,
          bool is_top_entry) -> core::Expected<ShaderArtifact> {
    const std::string label =
        !shader_entry.glsl.empty()
            ? shader_entry.glsl
            : (shader_key.empty() ? std::string("entry_shader") : std::string(shader_key));

    // 预读取明文 glsl 文件字节以纳入确定性 SHA-256（即使同时附带预编译产物）。
    std::string glsl_text;
    if (!shader_entry.glsl_source.empty()) {
      glsl_text = shader_entry.glsl_source;
    } else if (!shader_entry.glsl.empty()) {
      auto loaded_glsl = read_glsl_file_cached(shader_entry.glsl, label);
      if (!loaded_glsl) {
        return loaded_glsl.error();
      }
      glsl_text = std::move(loaded_glsl.value());
    }

    const std::uint32_t existing_ubo_size =
        pkg.manifest.shader_uniform_buffer(shader_key).size_bytes;
    if (has_precompiled_fast_path(shader_entry, existing_ubo_size)) {
      const auto tex_count =
          static_cast<std::uint32_t>(pkg.manifest.shader_textures(shader_key).size());
      return load_precompiled_shader_artifact(shader_entry, reader, existing_ubo_size, tex_count,
                                              label, diagnostics);
    }

    // 明文编译 + 反射补齐慢路径
    const auto merged_umap = build_merged_uniform_map(pkg.manifest, shader_entry);
    const std::vector<EffectTextureSlot>* declared_tex = nullptr;
    if (shader_entry.textures.has_value()) {
      declared_tex = &(*shader_entry.textures);
    } else if (pkg.manifest.has_explicit_textures) {
      declared_tex = &pkg.manifest.textures;
    }

    ShaderCompileRequest req;
    req.glsl_source = glsl_text;
    req.shader_name = label;
    req.entry_point = shader_entry.entry_point;
    req.effect_kind = pkg.manifest.kind;
    req.has_script = pkg.manifest.script.has_value();
    req.params = pkg.manifest.params;
    req.declared_textures = declared_tex;
    req.uniform_map = merged_umap.empty() ? nullptr : &merged_umap;

    auto compiled = compile_glsl_shader(req, diagnostics);
    if (!compiled) {
      return compiled.error();
    }

    ShaderArtifact artifact;
    artifact.vulkan_spv = std::move(compiled.value().vulkan_spv);
    artifact.metal_msl = std::move(compiled.value().metal_msl);
    artifact.entry_point = std::move(compiled.value().entry_point);

    if (!shader_entry.metal_macos_lib.empty()) {
      auto bytes = reader.read_file(shader_entry.metal_macos_lib);
      if (!bytes) return bytes.error();
      artifact.metal_macos_lib = std::move(bytes.value());
    }
    if (!shader_entry.metal_ios_lib.empty()) {
      auto bytes = reader.read_file(shader_entry.metal_ios_lib);
      if (!bytes) return bytes.error();
      artifact.metal_ios_lib = std::move(bytes.value());
    }

    // 回填反射出的 UniformBufferLayout 与自动推导的纹理槽位
    if (is_top_entry) {
      if (shader_entry.uniform_buffer.has_value() &&
          shader_entry.uniform_buffer->size_bytes == 0U) {
        shader_entry.uniform_buffer = std::move(compiled.value().uniform_buffer);
      } else if (!shader_entry.uniform_buffer.has_value() &&
                 pkg.manifest.uniform_buffer.size_bytes == 0U) {
        pkg.manifest.uniform_buffer = std::move(compiled.value().uniform_buffer);
      }
      if (declared_tex == nullptr) {
        pkg.manifest.textures = std::move(compiled.value().textures);
        pkg.manifest.has_explicit_textures = true;
      }
    } else {
      if (!shader_entry.uniform_buffer.has_value() ||
          shader_entry.uniform_buffer->size_bytes == 0U) {
        shader_entry.uniform_buffer = std::move(compiled.value().uniform_buffer);
      }
      if (declared_tex == nullptr) {
        shader_entry.textures = std::move(compiled.value().textures);
      }
    }

    return artifact;
  };

  // 1. 按字典序编译/加载多 Pass shaders 表（确保跨平台诊断顺序与哈希一致）。
  if (!pkg.manifest.shaders.empty()) {
    std::vector<std::string> sorted_names;
    sorted_names.reserve(pkg.manifest.shaders.size());
    for (const auto& [sname, _] : pkg.manifest.shaders) {
      sorted_names.push_back(sname);
    }
    std::sort(sorted_names.begin(), sorted_names.end());
    for (const std::string& sname : sorted_names) {
      EffectShaderEntry& sentry = pkg.manifest.shaders.at(sname);
      auto art = compile_or_load_entry(sentry, sname, /*is_top_entry=*/false);
      if (!art) {
        return art.error();
      }
      pkg.shaders.emplace(sname, std::move(art.value()));
    }
  }

  // 2. 编译/加载 entry_shader（若引用了 shaders[entry_shader_ref] 则直接零开销共享产物与反射布局）。
  if (!pkg.manifest.entry_shader_ref.empty()) {
    const std::string& ref_name = pkg.manifest.entry_shader_ref;
    const auto art_it = pkg.shaders.find(ref_name);
    const auto ent_it = pkg.manifest.shaders.find(ref_name);
    if (art_it == pkg.shaders.end() || ent_it == pkg.manifest.shaders.end()) {
      return ErrorCode::invalid_argument;
    }
    pkg.entry_shader = art_it->second;
    if (pkg.manifest.uniform_buffer.size_bytes == 0U &&
        ent_it->second.uniform_buffer.has_value()) {
      pkg.manifest.uniform_buffer = *ent_it->second.uniform_buffer;
    }
    if (!pkg.manifest.has_explicit_textures && ent_it->second.textures.has_value()) {
      pkg.manifest.textures = *ent_it->second.textures;
      pkg.manifest.has_explicit_textures = true;
    }
  } else if (!pkg.manifest.entry_shader.empty()) {
    auto entry_art =
        compile_or_load_entry(pkg.manifest.entry_shader, "", /*is_top_entry=*/true);
    if (!entry_art) {
      return entry_art.error();
    }
    pkg.entry_shader = std::move(entry_art.value());
  }

  // 校验反射回填后的所有 (UBO, textures) 无槽位冲突。
  if (!pkg.manifest.entry_shader.empty()) {
    if (has_ubo_texture_collision(pkg.manifest.shader_uniform_buffer(""),
                                  pkg.manifest.shader_textures(""))) {
      push_pkg_diag(diagnostics, "entry_shader", 0, 0,
                    "UBO binding collides with texture binding");
      return ErrorCode::invalid_argument;
    }
  }
  for (const auto& [shader_name, _] : pkg.manifest.shaders) {
    if (has_ubo_texture_collision(pkg.manifest.shader_uniform_buffer(shader_name),
                                  pkg.manifest.shader_textures(shader_name))) {
      push_pkg_diag(diagnostics, shader_name, 0, 0,
                    "UBO binding collides with texture binding");
      return ErrorCode::invalid_argument;
    }
  }

  auto load_package_assets_from_slots =
      [&](const std::vector<EffectTextureSlot>& slots) -> core::Status {
    for (const auto& tex : slots) {
      if (tex.source == TextureSource::package_asset && !pkg.assets.contains(tex.path)) {
        auto asset_bytes = reader.read_file(tex.path);
        if (!asset_bytes) {
          push_pkg_diag(diagnostics, tex.path, 0, 0,
                        "Package asset file not found: '" + tex.path + "'");
          return asset_bytes.error();
        }
        pkg.assets.emplace(tex.path, std::move(asset_bytes.value()));
      }
    }
    return {};
  };

  if (const core::Status st = load_package_assets_from_slots(pkg.manifest.textures); !st.ok()) {
    return st.error();
  }
  if (pkg.manifest.entry_shader.textures.has_value()) {
    if (const core::Status st =
            load_package_assets_from_slots(*pkg.manifest.entry_shader.textures);
        !st.ok()) {
      return st.error();
    }
  }
  for (const auto& [_, shader_entry] : pkg.manifest.shaders) {
    if (shader_entry.textures.has_value()) {
      if (const core::Status st = load_package_assets_from_slots(*shader_entry.textures);
          !st.ok()) {
        return st.error();
      }
    }
  }

  for (const std::string& extra_rel : reader.list_discoverable_assets()) {
    if (pkg.assets.contains(extra_rel)) {
      continue;
    }
    if (pkg.manifest.script.has_value() && pkg.manifest.script->entry == extra_rel) {
      continue;
    }
    auto asset_bytes = reader.read_file(extra_rel);
    if (!asset_bytes) {
      push_pkg_diag(diagnostics, extra_rel, 0, 0,
                    "Failed to read package asset: '" + extra_rel + "'");
      return asset_bytes.error();
    }
    pkg.assets.emplace(extra_rel, std::move(asset_bytes.value()));
  }

  if (pkg.manifest.script.has_value()) {
    auto script_bytes = reader.read_file(pkg.manifest.script->entry);
    if (!script_bytes) {
      push_pkg_diag(diagnostics, pkg.manifest.script->entry, 0, 0,
                    "Declared Lua script file not found: '" + pkg.manifest.script->entry + "'");
      return script_bytes.error();
    }
    if (script_bytes.value().size() > kMaxScriptFileBytes) {
      push_pkg_diag(diagnostics, pkg.manifest.script->entry, 0, 0,
                    "Lua script exceeds 1 MiB limit");
      return ErrorCode::container_read_failed;
    }
    pkg.script_source = bytes_to_string(script_bytes.value());
  }

  pkg.sha256 = compute_canonical_package_sha256(manifest_filename, manifest_bytes.value(), pkg,
                                                glsl_file_cache);
  return pkg;
}

core::Expected<std::unordered_map<std::string, std::vector<std::byte>>> extract_zip_archive(
    mz_zip_archive& archive) {
  const mz_uint num_files = mz_zip_reader_get_num_files(&archive);
  if (num_files > kMaxZipEntries) {
    return ErrorCode::invalid_argument;
  }

  std::unordered_map<std::string, std::vector<std::byte>> entries;
  entries.reserve(num_files);

  std::uint64_t total_uncompressed = 0U;

  for (mz_uint i = 0; i < num_files; ++i) {
    mz_zip_archive_file_stat st{};
    if (mz_zip_reader_file_stat(&archive, i, &st) == 0) {
      return ErrorCode::container_read_failed;
    }

    const std::string_view raw_name(st.m_filename);
    const bool is_dir = mz_zip_reader_is_file_a_directory(&archive, i) != 0;
    if (is_dir) {
      std::string_view dir_name = raw_name;
      while (!dir_name.empty() && dir_name.back() == '/') {
        dir_name.remove_suffix(1U);
      }
      if (!is_safe_relative_package_path(dir_name)) {
        return ErrorCode::invalid_argument;
      }
      continue;
    }

    if (!is_safe_relative_package_path(raw_name)) {
      return ErrorCode::invalid_argument;
    }

    if (st.m_uncomp_size > kMaxSingleFileBytes) {
      return ErrorCode::container_read_failed;
    }
    total_uncompressed += st.m_uncomp_size;
    if (total_uncompressed > kMaxTotalUncompressedBytes) {
      return ErrorCode::container_read_failed;
    }

    std::vector<std::byte> bytes(static_cast<std::size_t>(st.m_uncomp_size));
    std::byte dummy{0};
    void* dst_buf = bytes.empty() ? static_cast<void*>(&dummy) : static_cast<void*>(bytes.data());
    if (mz_zip_reader_extract_to_mem(&archive, i, dst_buf, bytes.size(), 0) == 0) {
      return ErrorCode::container_read_failed;
    }

    // 拒绝重名条目，防止 ZIP 歧义替换攻击（如双 manifest.json）。
    if (!entries.emplace(std::string(raw_name), std::move(bytes)).second) {
      return ErrorCode::invalid_argument;
    }
  }

  return entries;
}

std::string normalize_cache_path(const std::filesystem::path& path) {
  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::weakly_canonical(path, ec);
  if (ec) {
    return path.lexically_normal().generic_string();
  }
  return canon.generic_string();
}

std::string strip_shader_extension_stem(std::string_view rel_path,
                                        std::string_view fallback_stem) {
  if (rel_path.empty()) {
    return std::string(fallback_stem);
  }
  const std::size_t slash = rel_path.find_last_of('/');
  const std::size_t dot = rel_path.find_last_of('.');
  if (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash + 1U)) {
    return std::string(rel_path.substr(0U, dot));
  }
  return std::string(rel_path);
}

core::Expected<std::vector<std::byte>> build_deterministic_zip_bytes(
    const std::map<std::string, std::vector<std::byte>>& sorted_entries) {
  mz_zip_archive zip{};
  if (mz_zip_writer_init_heap(&zip, 0U, 4096U) == 0) {
    return ErrorCode::container_write_failed;
  }

  for (const auto& [arc_name, content] : sorted_entries) {
    if (!is_safe_relative_package_path(arc_name)) {
      mz_zip_writer_end(&zip);
      return ErrorCode::invalid_argument;
    }
    std::byte dummy{0};
    const void* ptr = content.empty() ? static_cast<const void*>(&dummy)
                                      : static_cast<const void*>(content.data());
    if (mz_zip_writer_add_mem(&zip, arc_name.c_str(), ptr, content.size(), MZ_BEST_COMPRESSION) ==
        0) {
      mz_zip_writer_end(&zip);
      return ErrorCode::container_write_failed;
    }
  }

  void* heap_buf = nullptr;
  std::size_t heap_size = 0U;
  if (mz_zip_writer_finalize_heap_archive(&zip, &heap_buf, &heap_size) == 0 ||
      heap_buf == nullptr) {
    if (heap_buf != nullptr) {
      std::free(heap_buf);
    }
    mz_zip_writer_end(&zip);
    return ErrorCode::container_write_failed;
  }
  mz_zip_writer_end(&zip);

  std::vector<std::byte> out(heap_size);
  if (heap_size > 0U) {
    std::memcpy(out.data(), heap_buf, heap_size);
  }
  std::free(heap_buf);
  return out;
}

}  // namespace

core::Expected<EffectPackage> load_effect_package_from_directory(
    const std::filesystem::path& dir_path, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  std::error_code ec;
  if (!std::filesystem::is_directory(dir_path, ec) || ec) {
    push_pkg_diag(diagnostics, dir_path.generic_string(), 0, 0, "Directory not found");
    return ErrorCode::container_open_failed;
  }
  const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(dir_path, ec);
  if (ec) {
    push_pkg_diag(diagnostics, dir_path.generic_string(), 0, 0, "Failed to resolve directory path");
    return ErrorCode::container_open_failed;
  }
  DirectoryFileReader reader(canonical_root);
  return assemble_package(reader, diagnostics);
}

core::Expected<EffectPackage> load_effect_package_from_zip_bytes(
    std::span<const std::byte> zip_bytes, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  if (zip_bytes.empty()) {
    push_pkg_diag(diagnostics, ".yafx", 0, 0, "ZIP archive bytes are empty");
    return ErrorCode::invalid_argument;
  }
  ScopedZipReader zip_reader;
  if (!zip_reader.init_mem(zip_bytes)) {
    push_pkg_diag(diagnostics, ".yafx", 0, 0, "Invalid or corrupted ZIP archive");
    return ErrorCode::container_open_failed;
  }
  auto extracted = extract_zip_archive(*zip_reader.get());
  if (!extracted) {
    push_pkg_diag(diagnostics, ".yafx", 0, 0, "ZIP archive failed security extraction check");
    return extracted.error();
  }
  ZipMemoryReader reader(std::move(extracted.value()));
  return assemble_package(reader, diagnostics);
}

core::Expected<EffectPackage> load_effect_package_from_zip_file(
    const std::filesystem::path& zip_path, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  auto zip_bytes =
      read_regular_file_bytes(zip_path, kMaxTotalUncompressedBytes, /*allow_empty=*/false);
  if (!zip_bytes) {
    push_pkg_diag(diagnostics, zip_path.generic_string(), 0, 0, "Failed to open .yafx archive");
    return zip_bytes.error();
  }
  return load_effect_package_from_zip_bytes(zip_bytes.value(), diagnostics);
}

core::Expected<EffectPackage> load_effect_package(
    const std::filesystem::path& path, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec) && !ec) {
    return load_effect_package_from_directory(path, diagnostics);
  }
  return load_effect_package_from_zip_file(path, diagnostics);
}

core::Expected<EffectPackage> compile_inline_effect_package(
    const InlineEffectSpec& spec, std::vector<ShaderCompileDiagnostic>* diagnostics) {
  if (spec.id.empty() || spec.version.empty()) {
    push_pkg_diag(diagnostics, "inline_effect", 0, 0,
                  "InlineEffectSpec requires non-empty id and version");
    return ErrorCode::invalid_argument;
  }
  if (spec.glsl_source.empty() && spec.entry_shader_name.empty() && spec.shaders.empty() &&
      spec.script_source.empty()) {
    push_pkg_diag(diagnostics, "inline_effect", 0, 0,
                  "InlineEffectSpec must provide glsl_source, named shaders, or Lua script_source");
    return ErrorCode::invalid_argument;
  }

  if (spec.view_box.has_value() && !spec.view_box->valid()) {
    push_pkg_diag(diagnostics, "inline_effect", 0, 0,
                  "InlineEffectSpec view_box width and height must be positive");
    return ErrorCode::invalid_argument;
  }

  if (spec.outputs.empty() || spec.outputs.size() > kMaxEffectOutputs) {
    push_pkg_diag(diagnostics, "inline_effect", 0, 0,
                  "InlineEffectSpec outputs count must be in [1, 8]");
    return ErrorCode::invalid_argument;
  }
  {
    std::unordered_set<std::string> seen_out;
    for (const std::string& port : spec.outputs) {
      if (!is_valid_effect_output_port_name(port) || !seen_out.insert(port).second) {
        push_pkg_diag(diagnostics, "inline_effect", 0, 0,
                      "InlineEffectSpec has invalid or duplicate output port '" + port + "'");
        return ErrorCode::invalid_argument;
      }
    }
  }

  auto check_pad = [](double v) noexcept {
    return v >= 0.0 && v <= kMaxBoundsPaddingPx;
  };
  if (!check_pad(spec.bounds_padding.top) || !check_pad(spec.bounds_padding.right) ||
      !check_pad(spec.bounds_padding.bottom) || !check_pad(spec.bounds_padding.left)) {
    push_pkg_diag(diagnostics, "inline_effect", 0, 0, "bounds_padding out of [0, 2048] range");
    return ErrorCode::invalid_argument;
  }

  EffectManifest manifest;
  manifest.schema_version = kSupportedManifestSchemaVersion;
  manifest.id = spec.id;
  manifest.version = spec.version;
  manifest.kind = spec.kind;
  manifest.bounds_padding = spec.bounds_padding;
  manifest.view_box = spec.view_box;
  manifest.outputs = spec.outputs;
  manifest.params = spec.params;
  manifest.textures = spec.textures;
  manifest.has_explicit_textures = spec.has_explicit_textures || !spec.textures.empty();

  for (const auto& [k, v] : spec.uniform_map) {
    manifest.uniform_map.emplace_back(k, v);
  }
  std::sort(manifest.uniform_map.begin(), manifest.uniform_map.end());

  if (!spec.script_source.empty()) {
    if (spec.script_source.size() > kMaxScriptFileBytes || spec.script_function.empty()) {
      push_pkg_diag(diagnostics, "inline_script.lua", 0, 0,
                    "Invalid Lua script size or empty function name");
      return ErrorCode::invalid_argument;
    }
    manifest.script = EffectScriptDecl{
        .engine = "lua54",
        .entry = "scripts/inline.lua",
        .function = spec.script_function,
    };
  }

  for (const auto& [sname, sspec] : spec.shaders) {
    if (sname.empty() || sspec.glsl_source.empty()) {
      push_pkg_diag(diagnostics, sname, 0, 0, "Inline named shader missing name or glsl_source");
      return ErrorCode::invalid_argument;
    }
    EffectShaderEntry sentry;
    sentry.glsl_source = sspec.glsl_source;
    sentry.entry_point = sspec.entry_point.empty() ? std::string("frag_main") : sspec.entry_point;
    sentry.textures = sspec.textures;
    for (const auto& [uk, uv] : sspec.uniform_map) {
      sentry.uniform_map.emplace_back(uk, uv);
    }
    std::sort(sentry.uniform_map.begin(), sentry.uniform_map.end());
    manifest.shaders.emplace(sname, std::move(sentry));
  }

  if (!spec.entry_shader_name.empty()) {
    const auto it = manifest.shaders.find(spec.entry_shader_name);
    if (it == manifest.shaders.end()) {
      push_pkg_diag(diagnostics, spec.entry_shader_name, 0, 0,
                    "entry_shader_name '" + spec.entry_shader_name + "' not found in shaders");
      return ErrorCode::invalid_argument;
    }
    manifest.entry_shader_ref = spec.entry_shader_name;
    manifest.entry_shader.glsl_source = it->second.glsl_source;
    manifest.entry_shader.entry_point = it->second.entry_point;
  } else if (!spec.glsl_source.empty()) {
    manifest.entry_shader.glsl_source = spec.glsl_source;
    manifest.entry_shader.entry_point =
        spec.entry_point.empty() ? std::string("frag_main") : spec.entry_point;
  }

  std::unordered_map<std::string, std::vector<std::byte>> mem_files;
  std::vector<std::string> explicit_asset_keys;
  explicit_asset_keys.reserve(spec.assets.size() + spec.svgs.size());
  for (const auto& [asset_path, asset_bytes] : spec.assets) {
    if (!is_safe_relative_package_path(asset_path)) {
      push_pkg_diag(diagnostics, asset_path, 0, 0, "Unsafe inline asset relative path");
      return ErrorCode::invalid_argument;
    }
    mem_files.emplace(asset_path, asset_bytes);
    explicit_asset_keys.push_back(asset_path);
  }
  for (const auto& [svg_path, svg_xml] : spec.svgs) {
    if (!is_safe_relative_package_path(svg_path) || svg_xml.empty()) {
      push_pkg_diag(diagnostics, svg_path, 0, 0,
                    "Unsafe or empty inline SVG asset '" + svg_path + "'");
      return ErrorCode::invalid_argument;
    }
    if (!mem_files.emplace(svg_path, string_to_bytes_vec(svg_xml)).second) {
      push_pkg_diag(diagnostics, svg_path, 0, 0,
                    "Duplicate inline asset path '" + svg_path + "'");
      return ErrorCode::invalid_argument;
    }
    explicit_asset_keys.push_back(svg_path);
  }
  if (manifest.script.has_value()) {
    mem_files.emplace(manifest.script->entry, string_to_bytes_vec(spec.script_source));
  }

  const std::string serialized_manifest =
      serialize_effect_manifest_json(manifest, /*include_uniform_buffer=*/false);
  mem_files.emplace("manifest.json", string_to_bytes_vec(serialized_manifest));

  ZipMemoryReader reader(std::move(mem_files), std::move(explicit_asset_keys));
  auto assembled = assemble_package(reader, diagnostics);
  if (!assembled) {
    return assembled.error();
  }

  // 若内联规格包含 Lua 5.4 脚本，执行即时沙箱语法与契约预检。
  if (const auto& script_spec = assembled.value().manifest.script; script_spec.has_value()) {
    LuaEffectParamEvaluator lua_eval;
    const SystemUniforms probe_sys{
        .progress = 0.5F,
        .duration_sec = 1.0F,
        .width = 1920.0F,
        .height = 1080.0F,
    };
    const auto eval_res =
        lua_eval.evaluate(assembled.value(), probe_sys, EvaluatedArgs{}, /*working_color_is_linear=*/true);
    if (!eval_res) {
      const std::string err = lua_eval.last_error_message();
      push_pkg_diag(diagnostics, script_spec->entry, extract_lua_error_line(err), 0, err);
      return eval_res.error();
    }
  }

  return assembled;
}

core::Expected<std::vector<std::byte>> pack_effect_package_to_zip_bytes(
    const std::filesystem::path& src_dir, EffectPackMode mode,
    std::vector<ShaderCompileDiagnostic>* diagnostics) {
  auto loaded = load_effect_package_from_directory(src_dir, diagnostics);
  if (!loaded) {
    return loaded.error();
  }
  const EffectPackage& pkg = loaded.value();

  // Lua 5.4 脚本语法与输出结构预检（确保打包产出的 .yafx 脚本 100% 合法可运行）。
  if (pkg.manifest.script.has_value()) {
    LuaEffectParamEvaluator lua_eval;
    const SystemUniforms probe_sys{
        .progress = 0.5F,
        .duration_sec = 1.0F,
        .width = 1920.0F,
        .height = 1080.0F,
    };
    const auto eval_res =
        lua_eval.evaluate(pkg, probe_sys, EvaluatedArgs{}, /*working_color_is_linear=*/true);
    if (!eval_res) {
      const std::string err = lua_eval.last_error_message();
      push_pkg_diag(diagnostics, pkg.manifest.script->entry, extract_lua_error_line(err), 0, err);
      return eval_res.error();
    }
  }

  std::error_code ec;
  const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(src_dir, ec);
  if (ec) {
    return ErrorCode::container_open_failed;
  }
  DirectoryFileReader dir_reader(canonical_root);

  std::map<std::string, std::vector<std::byte>> archive_entries;

  // 1. 收集所有已声明的 package_asset 以及 assets/ 目录下的其它非隐藏文件（对齐 tools/pack_yafx.py）。
  for (const auto& [asset_path, asset_bytes] : pkg.assets) {
    archive_entries[asset_path] = asset_bytes;
  }
  const std::filesystem::path assets_dir = canonical_root / "assets";
  if (std::filesystem::is_directory(assets_dir, ec) && !ec) {
    for (const auto& dir_entry : std::filesystem::recursive_directory_iterator(assets_dir, ec)) {
      if (ec) break;
      if (!dir_entry.is_regular_file(ec) || ec) continue;
      const std::string fname = dir_entry.path().filename().generic_string();
      if (fname.empty() || fname.front() == '.') continue;
      const std::string rel =
          std::filesystem::relative(dir_entry.path(), canonical_root, ec).generic_string();
      if (ec || !is_safe_relative_package_path(rel)) continue;
      if (!archive_entries.contains(rel)) {
        auto bytes = dir_reader.read_file(rel);
        if (!bytes) return bytes.error();
        archive_entries.emplace(rel, std::move(bytes.value()));
      }
    }
  }

  // 2. 收集可选 Lua 脚本源码。
  if (pkg.manifest.script.has_value()) {
    archive_entries[pkg.manifest.script->entry] = string_to_bytes_vec(pkg.script_source);
  }

  // 3. 按模式写出着色器产物与规范化 manifest.json。
  EffectManifest out_manifest = pkg.manifest;
  const std::string entry_ref = out_manifest.entry_shader_ref;
  out_manifest.entry_shader_ref.clear();

  if (mode == EffectPackMode::precompiled) {
    out_manifest.uniform_map.clear();
    std::unordered_set<std::string> seen_stems;

    std::vector<std::string> sorted_names;
    sorted_names.reserve(out_manifest.shaders.size());
    for (const auto& [sname, _] : out_manifest.shaders) {
      sorted_names.push_back(sname);
    }
    std::sort(sorted_names.begin(), sorted_names.end());

    for (const std::string& sname : sorted_names) {
      EffectShaderEntry& sentry = out_manifest.shaders.at(sname);
      const ShaderArtifact& sart = pkg.shaders.at(sname);
      const std::string src_hint =
          !sentry.glsl.empty() ? sentry.glsl : sentry.vulkan_spv;
      const std::string stem = strip_shader_extension_stem(src_hint, "shaders/" + sname);
      if (!seen_stems.insert(stem).second) {
        push_pkg_diag(diagnostics, sname, 0, 0,
                      "Duplicate shader output stem '" + stem + "'");
        return ErrorCode::invalid_argument;
      }
      const std::string spv_rel = stem + ".spv";
      archive_entries[spv_rel] = sart.vulkan_spv;
      sentry.vulkan_spv = spv_rel;

      if (!sart.metal_msl.empty()) {
        const std::string msl_rel = stem + ".metal";
        archive_entries[msl_rel] = string_to_bytes_vec(sart.metal_msl);
        sentry.metal_msl = msl_rel;
        sentry.glsl.clear();
        sentry.glsl_source.clear();
      } else {
        sentry.metal_msl.clear();
        // 非 Metal 宿主（YACUT_ENABLE_MSL_TRANSPILER=OFF）打包时未生成 .metal：
        // 若存在明文 GLSL，保留 .frag 文件进包，确保该包发往 macOS/iOS 时仍可由端侧即时转译运行。
        const std::string frag_rel = stem + ".frag";
        if (!sentry.glsl_source.empty()) {
          archive_entries[frag_rel] = string_to_bytes_vec(sentry.glsl_source);
          sentry.glsl = frag_rel;
          sentry.glsl_source.clear();
        } else if (!sentry.glsl.empty()) {
          if (auto raw = dir_reader.read_file(sentry.glsl)) {
            archive_entries[frag_rel] = std::move(raw.value());
            sentry.glsl = frag_rel;
          }
        }
      }
      if (!sart.metal_macos_lib.empty() && !sentry.metal_macos_lib.empty()) {
        archive_entries[sentry.metal_macos_lib] = sart.metal_macos_lib;
      } else {
        sentry.metal_macos_lib.clear();
      }
      if (!sart.metal_ios_lib.empty() && !sentry.metal_ios_lib.empty()) {
        archive_entries[sentry.metal_ios_lib] = sart.metal_ios_lib;
      } else {
        sentry.metal_ios_lib.clear();
      }
      sentry.uniform_map.clear();
      if (!sentry.uniform_buffer.has_value()) {
        sentry.uniform_buffer = pkg.manifest.shader_uniform_buffer(sname);
      }
    }

    if (!entry_ref.empty()) {
      const EffectShaderEntry& ref_out = out_manifest.shaders.at(entry_ref);
      EffectShaderEntry entry_out;
      entry_out.vulkan_spv = ref_out.vulkan_spv;
      entry_out.metal_macos_lib = ref_out.metal_macos_lib;
      entry_out.metal_ios_lib = ref_out.metal_ios_lib;
      entry_out.metal_msl = ref_out.metal_msl;
      entry_out.glsl = ref_out.glsl;
      entry_out.entry_point = ref_out.entry_point;
      if (out_manifest.entry_shader.textures.has_value()) {
        entry_out.textures = out_manifest.entry_shader.textures;
      }
      out_manifest.entry_shader = std::move(entry_out);
    } else if (!out_manifest.entry_shader.empty()) {
      EffectShaderEntry& eentry = out_manifest.entry_shader;
      const std::string src_hint =
          !eentry.glsl.empty() ? eentry.glsl : eentry.vulkan_spv;
      const std::string stem = strip_shader_extension_stem(src_hint, "shaders/main");
      const std::string spv_rel = stem + ".spv";
      archive_entries[spv_rel] = pkg.entry_shader.vulkan_spv;
      eentry.vulkan_spv = spv_rel;

      if (!pkg.entry_shader.metal_msl.empty()) {
        const std::string msl_rel = stem + ".metal";
        archive_entries[msl_rel] = string_to_bytes_vec(pkg.entry_shader.metal_msl);
        eentry.metal_msl = msl_rel;
        eentry.glsl.clear();
        eentry.glsl_source.clear();
      } else {
        eentry.metal_msl.clear();
        const std::string frag_rel = stem + ".frag";
        if (!eentry.glsl_source.empty()) {
          archive_entries[frag_rel] = string_to_bytes_vec(eentry.glsl_source);
          eentry.glsl = frag_rel;
          eentry.glsl_source.clear();
        } else if (!eentry.glsl.empty()) {
          if (auto raw = dir_reader.read_file(eentry.glsl)) {
            archive_entries[frag_rel] = std::move(raw.value());
            eentry.glsl = frag_rel;
          }
        }
      }
      if (!pkg.entry_shader.metal_macos_lib.empty() && !eentry.metal_macos_lib.empty()) {
        archive_entries[eentry.metal_macos_lib] = pkg.entry_shader.metal_macos_lib;
      } else {
        eentry.metal_macos_lib.clear();
      }
      if (!pkg.entry_shader.metal_ios_lib.empty() && !eentry.metal_ios_lib.empty()) {
        archive_entries[eentry.metal_ios_lib] = pkg.entry_shader.metal_ios_lib;
      } else {
        eentry.metal_ios_lib.clear();
      }
      eentry.uniform_map.clear();
    }

    const std::string manifest_json =
        serialize_effect_manifest_json(out_manifest, /*include_uniform_buffer=*/true);
    archive_entries["manifest.json"] = string_to_bytes_vec(manifest_json);
  } else {
    // EffectPackMode::source — 仅打包明文 .frag、Lua 脚本、素材与精简 manifest.json
    auto emit_source_shader = [&](EffectShaderEntry& sentry,
                                  const std::string& fallback_rel) -> core::Status {
      std::string glsl_rel = sentry.glsl.empty() ? fallback_rel : sentry.glsl;
      if (!is_safe_relative_package_path(glsl_rel)) {
        return ErrorCode::invalid_argument;
      }
      if (!sentry.glsl_source.empty()) {
        archive_entries[glsl_rel] = string_to_bytes_vec(sentry.glsl_source);
      } else if (!sentry.glsl.empty()) {
        auto raw = dir_reader.read_file(sentry.glsl);
        if (!raw) {
          push_pkg_diag(diagnostics, sentry.glsl, 0, 0,
                        "Source packing requires plaintext GLSL file '" + sentry.glsl + "'");
          return raw.error();
        }
        archive_entries[glsl_rel] = std::move(raw.value());
      } else {
        push_pkg_diag(diagnostics, fallback_rel, 0, 0,
                      "Cannot pack in '--mode source': package has no plaintext GLSL shader");
        return ErrorCode::invalid_argument;
      }
      sentry.glsl = glsl_rel;
      sentry.glsl_source.clear();
      sentry.vulkan_spv.clear();
      sentry.metal_macos_lib.clear();
      sentry.metal_ios_lib.clear();
      sentry.metal_msl.clear();
      sentry.uniform_buffer.reset();
      return {};
    };

    for (auto& [sname, sentry] : out_manifest.shaders) {
      const core::Status st = emit_source_shader(sentry, "shaders/" + sname + ".frag");
      if (!st.ok()) {
        return st.error();
      }
    }

    if (!entry_ref.empty()) {
      out_manifest.entry_shader = EffectShaderEntry{};
      out_manifest.entry_shader_ref = entry_ref;
    } else if (!out_manifest.entry_shader.empty()) {
      const core::Status st = emit_source_shader(out_manifest.entry_shader, "shaders/main.frag");
      if (!st.ok()) {
        return st.error();
      }
    }

    out_manifest.uniform_buffer = UniformBufferLayout{};
    const std::string manifest_json =
        serialize_effect_manifest_json(out_manifest, /*include_uniform_buffer=*/false);
    archive_entries["manifest.json"] = string_to_bytes_vec(manifest_json);
  }

  return build_deterministic_zip_bytes(archive_entries);
}

core::Status pack_effect_package_to_file(const std::filesystem::path& src_dir,
                                         const std::filesystem::path& out_yafx_path,
                                         EffectPackMode mode,
                                         std::vector<ShaderCompileDiagnostic>* diagnostics) {
  if (out_yafx_path.empty()) {
    return ErrorCode::invalid_argument;
  }
  auto zip_bytes = pack_effect_package_to_zip_bytes(src_dir, mode, diagnostics);
  if (!zip_bytes) {
    return zip_bytes.error();
  }

  std::error_code ec;
  const std::filesystem::path parent = out_yafx_path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return ErrorCode::container_write_failed;
    }
  }

  std::ofstream ofs(out_yafx_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return ErrorCode::container_open_failed;
  }
  if (!zip_bytes.value().empty()) {
    ofs.write(reinterpret_cast<const char*>(zip_bytes.value().data()),
              static_cast<std::streamsize>(zip_bytes.value().size()));
  }
  ofs.flush();
  if (!ofs.good()) {
    return ErrorCode::container_write_failed;
  }
  return {};
}

// ---- EffectPackageRegistry -----------------------------------------------

std::shared_ptr<const EffectPackage> EffectPackageRegistry::intern_locked(EffectPackage&& pkg) {
  const auto it = by_sha256_.find(pkg.sha256);
  if (it != by_sha256_.end()) {
    return it->second;
  }
  std::string key = pkg.sha256;
  auto shared = std::make_shared<const EffectPackage>(std::move(pkg));
  by_sha256_.emplace(std::move(key), shared);
  return shared;
}

core::Expected<std::shared_ptr<const EffectPackage>> EffectPackageRegistry::load_from_path(
    const std::filesystem::path& path) {
  const std::string norm_path = normalize_cache_path(path);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto path_it = by_path_.find(norm_path); path_it != by_path_.end()) {
      if (const auto sha_it = by_sha256_.find(path_it->second); sha_it != by_sha256_.end()) {
        return sha_it->second;
      }
    }
  }
  return reload_from_path(path);
}

core::Expected<std::shared_ptr<const EffectPackage>> EffectPackageRegistry::reload_from_path(
    const std::filesystem::path& path) {
  const std::string norm_path = normalize_cache_path(path);
  auto loaded = load_effect_package(path);
  if (!loaded) {
    return loaded.error();
  }

  std::lock_guard<std::mutex> lock(mutex_);
  auto shared = intern_locked(std::move(loaded.value()));
  by_path_[norm_path] = shared->sha256;
  return shared;
}

core::Expected<std::shared_ptr<const EffectPackage>> EffectPackageRegistry::load_from_zip_bytes(
    std::span<const std::byte> zip_bytes) {
  auto loaded = load_effect_package_from_zip_bytes(zip_bytes);
  if (!loaded) {
    return loaded.error();
  }

  std::lock_guard<std::mutex> lock(mutex_);
  return intern_locked(std::move(loaded.value()));
}

core::Status EffectPackageRegistry::register_package(std::string logical_id,
                                                     const std::filesystem::path& local_path) {
  if (logical_id.empty()) {
    return ErrorCode::invalid_argument;
  }
  // 显式注册路径时始终刷新磁盘内容，避免开发期原地覆盖 .yafx 后命中陈旧路径缓存。
  auto loaded = reload_from_path(local_path);
  if (!loaded) {
    return loaded.error();
  }
  return register_package(std::move(logical_id), std::move(loaded.value()));
}

core::Status EffectPackageRegistry::register_package(
    std::string logical_id, std::shared_ptr<const EffectPackage> package) {
  if (logical_id.empty() || !package) {
    return ErrorCode::invalid_argument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!package->sha256.empty()) {
    const auto it = by_sha256_.find(package->sha256);
    if (it != by_sha256_.end()) {
      package = it->second;
    } else {
      by_sha256_.emplace(package->sha256, package);
    }
  }
  by_logical_id_[std::move(logical_id)] = std::move(package);
  return {};
}

bool EffectPackageRegistry::unregister_package(std::string_view logical_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = by_logical_id_.find(std::string(logical_id));
  if (it == by_logical_id_.end()) {
    return false;
  }
  by_logical_id_.erase(it);
  return true;
}

std::shared_ptr<const EffectPackage> EffectPackageRegistry::find_by_id(
    std::string_view logical_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = by_logical_id_.find(std::string(logical_id));
  return it == by_logical_id_.end() ? nullptr : it->second;
}

std::shared_ptr<const EffectPackage> EffectPackageRegistry::find_by_sha256(
    std::string_view sha256) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = by_sha256_.find(std::string(sha256));
  return it == by_sha256_.end() ? nullptr : it->second;
}

std::size_t EffectPackageRegistry::cached_package_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return by_sha256_.size();
}

std::size_t EffectPackageRegistry::registered_id_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return by_logical_id_.size();
}

std::shared_ptr<EffectPackageRegistry> EffectPackageRegistry::clone_snapshot() const {
  auto copy = std::make_shared<EffectPackageRegistry>();
  std::lock_guard<std::mutex> lock(mutex_);
  copy->by_sha256_ = by_sha256_;
  copy->by_path_ = by_path_;
  copy->by_logical_id_ = by_logical_id_;
  return copy;
}

void EffectPackageRegistry::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  by_logical_id_.clear();
  by_path_.clear();
  by_sha256_.clear();
}

}  // namespace yacut::effect
