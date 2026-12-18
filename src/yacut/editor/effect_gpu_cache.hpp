// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// .yafx 特效包 GPU 资源缓存（挂在 OpContext 侧）：
// - 按 (package_sha256, shader_name, output_format) 缓存已加载的 hal::ShaderProgramHandle；
// - 按 (package_sha256, asset_rel_path, color_mode, working_color.transfer) 有界 LRU 缓存
//   包内静态图片纹理（懒解码 + RGBA8 上传），严格区分 data 与 working_color；
// - 转发引擎内置 1x1 占位纹理查询（builtin_texture）；
// - 在 OpContext::shutdown() / 析构阶段显式 clear()，早于 IRenderer / IGpuContext 释放所有
//   ShaderProgramHandle 与纹理 FrameRef。

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/hal/image_decoder.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {

class EffectGpuCache {
 public:
  static constexpr std::size_t kDefaultMaxTextureEntries = 64U;
  static constexpr std::size_t kDefaultMaxTextureBytes = 64ULL * 1024ULL * 1024ULL;

  EffectGpuCache(hal::IRenderer& renderer,
                 const std::vector<std::unique_ptr<hal::IImageDecoder>>& image_decoders) noexcept;
  ~EffectGpuCache();

  EffectGpuCache(const EffectGpuCache&) = delete;
  EffectGpuCache& operator=(const EffectGpuCache&) = delete;

  // 获取或加载指定特效包的着色器管线：
  // - shader_name 为空表示使用 pkg.entry_shader；非空则在 pkg.shaders 中按名查找（Phase 5 多 Pass）；
  // - 自动按平台挑选预编译 Metal 库（macOS/iOS）并保留 metal_msl 回退及 vulkan_spv。
  core::Expected<hal::ShaderProgramHandle> get_or_load_program(const effect::EffectPackage& pkg,
                                                               std::string_view shader_name,
                                                               hal::PixelFormat output_format);

  // 获取或懒解码上传包内静态图片素材（如噪声图/遮罩/光斑），按有界 LRU 缓存复用。
  core::Expected<core::FrameRef> get_or_load_asset_texture(const effect::EffectPackage& pkg,
                                                           std::string_view asset_rel_path,
                                                           effect::TextureColorMode color_mode,
                                                           const hal::ColorInfo& working_color);

  // 获取引擎内置 1x1 占位纹理（转发给 ICustomShaderRenderer::builtin_texture）。
  core::Expected<core::FrameRef> get_builtin_texture(hal::BuiltinTextureKind kind);

  // 调整静态纹理 LRU 预算（条目上限至少为 1；超出部分立即按 LRU 淘汰）。
  void set_texture_cache_budget(std::size_t max_entries, std::size_t max_bytes) noexcept;

  std::size_t program_cache_size() const noexcept;
  std::size_t texture_cache_size() const noexcept;
  std::size_t texture_cache_bytes() const noexcept;

  // 卸载所有已缓存的 ShaderProgramHandle 并清空静态纹理 LRU（须在渲染器析构前调用）。
  void clear() noexcept;

 private:
  struct ProgramKey {
    std::string cache_key;
    hal::PixelFormat output_format = hal::PixelFormat::rgba16f;

    bool operator==(const ProgramKey&) const noexcept = default;
  };

  struct ProgramKeyHash {
    std::size_t operator()(const ProgramKey& k) const noexcept;
  };

  struct AssetTextureKey {
    std::string package_sha256;
    std::string asset_rel_path;
    effect::TextureColorMode color_mode = effect::TextureColorMode::data;
    hal::TransferFunction working_transfer = hal::TransferFunction::sdr;

    bool operator==(const AssetTextureKey&) const noexcept = default;
  };

  struct AssetTextureKeyHash {
    std::size_t operator()(const AssetTextureKey& k) const noexcept;
  };

  struct TextureCacheEntry {
    AssetTextureKey key;
    core::FrameRef frame;
    std::size_t approx_bytes = 0;
  };

  void evict_lru_locked(std::vector<core::FrameRef>& evicted) noexcept;

  hal::IRenderer& renderer_;
  const std::vector<std::unique_ptr<hal::IImageDecoder>>& image_decoders_;

  mutable std::mutex mutex_;
  std::unordered_map<ProgramKey, hal::ShaderProgramHandle, ProgramKeyHash> program_cache_;

  std::list<TextureCacheEntry> texture_lru_;
  std::unordered_map<AssetTextureKey, std::list<TextureCacheEntry>::iterator, AssetTextureKeyHash>
      texture_index_;
  std::size_t texture_bytes_ = 0;
  std::size_t max_texture_entries_ = kDefaultMaxTextureEntries;
  std::size_t max_texture_bytes_ = kDefaultMaxTextureBytes;
};

}  // namespace yacut::editor
