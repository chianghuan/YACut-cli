// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// .yafx 不可变资源包快照（EffectPackage）与线程安全去重注册表（EffectPackageRegistry）。
// - 支持从 .yafx ZIP 归档（miniz）或开发期裸目录加载；
// - 强制 ZIP/目录路径穿越防护与 SPIR-V 1.3 白名单门禁校验；
// - 基于内容 SHA-256 去重共享不可变快照，支持按逻辑 ID 动态热注册与注销。

#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/effect/effect_manifest.hpp"

namespace yacut::effect {

inline constexpr std::uint32_t kMaxZipEntries = 1024U;

struct ShaderArtifact {
  std::vector<std::byte> vulkan_spv;
  std::vector<std::byte> metal_macos_lib;
  std::vector<std::byte> metal_ios_lib;
  std::string metal_msl;
  std::string entry_point = "frag_main";
};

// 加载校验完成后的不可变特效包快照（发布后只读，跨 Player / Exporter / Grabber 零拷贝共享）。
// NOLINTNEXTLINE(bugprone-exception-escape) — MSVC std::unordered_map move ctor is not noexcept
struct EffectPackage {
  EffectManifest manifest;
  ShaderArtifact entry_shader;
  // Phase 5 多 Pass 预留：与 manifest.shaders 对应的已加载着色器产物。
  std::unordered_map<std::string, ShaderArtifact> shaders;
  // 包内素材原始字节（键为 manifest.textures[].path 相对路径，如 "assets/noise_mask.png"）。
  std::unordered_map<std::string, std::vector<std::byte>> assets;
  // Phase 4 Lua 脚本预留：源码与预编译字节码。
  std::string script_source;
  std::vector<std::byte> script_bytecode;
  // 规范化内容指纹（64 字符小写十六进制 SHA-256），ZIP 与等价裸目录产出完全一致的哈希。
  std::string sha256;
  std::vector<std::string> warnings;
};

core::Expected<EffectPackage> load_effect_package_from_directory(
    const std::filesystem::path& dir_path);
core::Expected<EffectPackage> load_effect_package_from_zip_file(
    const std::filesystem::path& zip_path);
core::Expected<EffectPackage> load_effect_package_from_zip_bytes(
    std::span<const std::byte> zip_bytes);
core::Expected<EffectPackage> load_effect_package(const std::filesystem::path& path);

// 线程安全 .yafx 特效包缓存与逻辑 ID 注册表。
class EffectPackageRegistry {
 public:
  EffectPackageRegistry() = default;
  EffectPackageRegistry(const EffectPackageRegistry&) = delete;
  EffectPackageRegistry& operator=(const EffectPackageRegistry&) = delete;

  // 从 .yafx ZIP 文件或裸目录加载；命中路径或 SHA-256 缓存时复用同一不可变快照。
  core::Expected<std::shared_ptr<const EffectPackage>> load_from_path(
      const std::filesystem::path& path);

  // 强制从磁盘重新读取并刷新路径缓存（若内容 SHA-256 未变仍复用既有快照）。
  core::Expected<std::shared_ptr<const EffectPackage>> reload_from_path(
      const std::filesystem::path& path);

  // 从内存中的 .yafx ZIP 字节加载并按 SHA-256 去重缓存。
  core::Expected<std::shared_ptr<const EffectPackage>> load_from_zip_bytes(
      std::span<const std::byte> zip_bytes);

  // 将本地 .yafx 或裸目录绑定到逻辑 package_id（允许重复注册以热更新同一 ID）。
  core::Status register_package(std::string logical_id, const std::filesystem::path& local_path);
  core::Status register_package(std::string logical_id,
                                std::shared_ptr<const EffectPackage> package);

  // 解除逻辑 package_id 绑定；返回是否存在并成功移除。
  bool unregister_package(std::string_view logical_id);

  std::shared_ptr<const EffectPackage> find_by_id(std::string_view logical_id) const;
  std::shared_ptr<const EffectPackage> find_by_sha256(std::string_view sha256) const;

  std::size_t cached_package_count() const;
  std::size_t registered_id_count() const;
  // 拷贝注册表映射快照（仅递增不可变 EffectPackage 的 shared_ptr 引用计数，用于 YACutEditor::clone 隔离）。
  std::shared_ptr<EffectPackageRegistry> clone_snapshot() const;
  void clear();

 private:
  std::shared_ptr<const EffectPackage> intern_locked(EffectPackage&& pkg);

  mutable std::mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<const EffectPackage>> by_sha256_;
  std::unordered_map<std::string, std::string> by_path_;
  std::unordered_map<std::string, std::shared_ptr<const EffectPackage>> by_logical_id_;
};

}  // namespace yacut::effect
