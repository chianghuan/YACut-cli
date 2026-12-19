// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/effect/effect_package.hpp"

#include <miniz.h>

#include <cstdint>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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

std::span<const std::byte> string_as_bytes(const std::string& text) noexcept {
  if (text.empty()) {
    return {};
  }
  return std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size());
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
};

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

 private:
  std::filesystem::path canonical_root_;
};

class ZipMemoryReader final : public IPackageFileReader {
 public:
  explicit ZipMemoryReader(std::unordered_map<std::string, std::vector<std::byte>> entries)
      : entries_(std::move(entries)) {}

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

 private:
  std::unordered_map<std::string, std::vector<std::byte>> entries_;
};

void hash_u64_le(Sha256& hasher, std::uint64_t v) noexcept {
  std::byte buf[8]{};
  for (int i = 0; i < 8; ++i) {
    buf[i] = static_cast<std::byte>((v >> static_cast<unsigned>(i * 8)) & 0xFFU);
  }
  hasher.update(std::span<const std::byte>(buf, 8U));
}

core::Expected<ShaderArtifact> load_shader_artifact(const EffectShaderEntry& entry,
                                                    const IPackageFileReader& reader,
                                                    std::uint32_t ubo_size_bytes,
                                                    std::uint32_t texture_count) {
  if (ubo_size_bytes > kMaxUboSizeBytes || texture_count > kMaxTextureBindings) {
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
    const core::Status gate =
        validate_spirv_binary(artifact.vulkan_spv, ubo_size_bytes, texture_count);
    if (!gate.ok()) {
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
      return bytes.error();
    }
    artifact.metal_msl = bytes_to_string(bytes.value());
  }

  return artifact;
}

void collect_shader_hash_views(const EffectShaderEntry& entry, const ShaderArtifact& artifact,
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
}

core::Expected<EffectPackage> assemble_package(const IPackageFileReader& reader) {
  auto manifest_bytes = reader.read_file("manifest.json");
  if (!manifest_bytes) {
    return manifest_bytes.error();
  }

  const std::string_view manifest_text =
      manifest_bytes.value().empty()
          ? std::string_view{}
          : std::string_view(reinterpret_cast<const char*>(manifest_bytes.value().data()),
                             manifest_bytes.value().size());

  std::vector<std::string> warnings;
  auto parsed_manifest = parse_effect_manifest(manifest_text, &warnings);
  if (!parsed_manifest) {
    return parsed_manifest.error();
  }

  EffectPackage pkg;
  pkg.manifest = std::move(parsed_manifest.value());
  pkg.warnings = std::move(warnings);

  if (!pkg.manifest.entry_shader.empty()) {
    const std::uint32_t entry_ubo_size = pkg.manifest.shader_uniform_buffer("").size_bytes;
    const auto entry_tex_count =
        static_cast<std::uint32_t>(pkg.manifest.shader_textures("").size());
    auto entry_art =
        load_shader_artifact(pkg.manifest.entry_shader, reader, entry_ubo_size, entry_tex_count);
    if (!entry_art) {
      return entry_art.error();
    }
    pkg.entry_shader = std::move(entry_art.value());
  }

  for (const auto& [shader_name, shader_entry] : pkg.manifest.shaders) {
    const std::uint32_t shader_ubo_size =
        pkg.manifest.shader_uniform_buffer(shader_name).size_bytes;
    const auto shader_tex_count =
        static_cast<std::uint32_t>(pkg.manifest.shader_textures(shader_name).size());
    auto art =
        load_shader_artifact(shader_entry, reader, shader_ubo_size, shader_tex_count);
    if (!art) {
      return art.error();
    }
    pkg.shaders.emplace(shader_name, std::move(art.value()));
  }

  auto load_package_assets_from_slots =
      [&](const std::vector<EffectTextureSlot>& slots) -> core::Status {
    for (const auto& tex : slots) {
      if (tex.source == TextureSource::package_asset && !pkg.assets.contains(tex.path)) {
        auto asset_bytes = reader.read_file(tex.path);
        if (!asset_bytes) {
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

  if (pkg.manifest.script.has_value()) {
    auto script_bytes = reader.read_file(pkg.manifest.script->entry);
    if (!script_bytes) {
      return script_bytes.error();
    }
    if (script_bytes.value().size() > kMaxScriptFileBytes) {
      return ErrorCode::container_read_failed;
    }
    pkg.script_source = bytes_to_string(script_bytes.value());
  }

  // 零拷贝规范化内容指纹：按相对路径字典序将全部参与包语义的文件视图喂入 SHA-256。
  std::map<std::string, std::span<const std::byte>> hash_views;
  hash_views.emplace("manifest.json", std::span<const std::byte>(manifest_bytes.value()));
  if (!pkg.manifest.entry_shader.empty()) {
    collect_shader_hash_views(pkg.manifest.entry_shader, pkg.entry_shader, hash_views);
  }
  for (const auto& [shader_name, shader_entry] : pkg.manifest.shaders) {
    const auto it = pkg.shaders.find(shader_name);
    if (it != pkg.shaders.end()) {
      collect_shader_hash_views(shader_entry, it->second, hash_views);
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
  pkg.sha256 = hasher.finalize_hex();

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

}  // namespace

core::Expected<EffectPackage> load_effect_package_from_directory(
    const std::filesystem::path& dir_path) {
  std::error_code ec;
  if (!std::filesystem::is_directory(dir_path, ec) || ec) {
    return ErrorCode::container_open_failed;
  }
  const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(dir_path, ec);
  if (ec) {
    return ErrorCode::container_open_failed;
  }
  DirectoryFileReader reader(canonical_root);
  return assemble_package(reader);
}

core::Expected<EffectPackage> load_effect_package_from_zip_bytes(
    std::span<const std::byte> zip_bytes) {
  if (zip_bytes.empty()) {
    return ErrorCode::invalid_argument;
  }
  ScopedZipReader zip_reader;
  if (!zip_reader.init_mem(zip_bytes)) {
    return ErrorCode::container_open_failed;
  }
  auto extracted = extract_zip_archive(*zip_reader.get());
  if (!extracted) {
    return extracted.error();
  }
  ZipMemoryReader reader(std::move(extracted.value()));
  return assemble_package(reader);
}

core::Expected<EffectPackage> load_effect_package_from_zip_file(
    const std::filesystem::path& zip_path) {
  auto zip_bytes =
      read_regular_file_bytes(zip_path, kMaxTotalUncompressedBytes, /*allow_empty=*/false);
  if (!zip_bytes) {
    return zip_bytes.error();
  }
  return load_effect_package_from_zip_bytes(zip_bytes.value());
}

core::Expected<EffectPackage> load_effect_package(const std::filesystem::path& path) {
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec) && !ec) {
    return load_effect_package_from_directory(path);
  }
  return load_effect_package_from_zip_file(path);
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
