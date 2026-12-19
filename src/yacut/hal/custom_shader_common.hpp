// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Custom Shader Renderer 跨后端公共契约辅助（供 Vulkan / Metal 后端与 EffectGpuCache 共享）：
// - (cache_key, output_format) 程序缓存键与哈希；
// - 2x3 采样器网格索引（filter x address）；
// - 1x1 内置占位纹理像素表（black / white / transparent）；
// - 静态纹理描述校验、硬件 sRGB 解码判定、输出目标校验与 ColorInfo 归一化。

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "yacut/core/error.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::hal {

inline constexpr std::uint32_t kMaxCustomShaderUboBytes = 16384U;
inline constexpr std::size_t kCustomShaderSamplerCount = 6U;
inline constexpr std::size_t kBuiltinTextureCount = 3U;

constexpr bool is_supported_custom_shader_output_format(PixelFormat fmt) noexcept {
  return fmt == PixelFormat::bgra8 || fmt == PixelFormat::rgba8 || fmt == PixelFormat::rgba16f;
}

constexpr std::size_t sampler_filter_index(SamplerFilter filter) noexcept {
  return (filter == SamplerFilter::nearest) ? 1U : 0U;
}

constexpr std::size_t sampler_address_index(SamplerAddress address) noexcept {
  switch (address) {
    case SamplerAddress::clamp_to_edge:
      return 0U;
    case SamplerAddress::repeat:
      return 1U;
    case SamplerAddress::mirrored_repeat:
      return 2U;
  }
  return 0U;
}

constexpr std::size_t sampler_grid_index(SamplerFilter filter, SamplerAddress address) noexcept {
  return sampler_filter_index(filter) * 3U + sampler_address_index(address);
}

struct ProgramCacheKey {
  std::string cache_key;
  PixelFormat output_format = PixelFormat::rgba16f;

  friend bool operator==(const ProgramCacheKey&, const ProgramCacheKey&) noexcept = default;
};

struct ProgramCacheKeyHash {
  std::size_t operator()(const ProgramCacheKey& key) const noexcept {
    const std::size_t h1 = std::hash<std::string>{}(key.cache_key);
    const std::size_t h2 =
        std::hash<std::size_t>{}(static_cast<std::size_t>(key.output_format));
    return h1 ^ (h2 + 0x9e3779b9U + (h1 << 6U) + (h1 >> 2U));
  }
};

struct BuiltinTextureInfo {
  std::size_t index = 0;
  std::array<std::uint8_t, 4> rgba8_pixel{0U, 0U, 0U, 255U};
};

constexpr std::optional<BuiltinTextureInfo> lookup_builtin_texture_info(
    BuiltinTextureKind kind) noexcept {
  switch (kind) {
    case BuiltinTextureKind::black:
      return BuiltinTextureInfo{0U, std::array<std::uint8_t, 4>{0U, 0U, 0U, 255U}};
    case BuiltinTextureKind::white:
      return BuiltinTextureInfo{1U, std::array<std::uint8_t, 4>{255U, 255U, 255U, 255U}};
    case BuiltinTextureKind::transparent:
      return BuiltinTextureInfo{2U, std::array<std::uint8_t, 4>{0U, 0U, 0U, 0U}};
  }
  return std::nullopt;
}

inline core::ErrorCode validate_static_texture_desc(const StaticTextureDesc& desc,
                                                    std::uint32_t max_texture_size) noexcept {
  if (desc.width == 0 || desc.height == 0 || desc.width > max_texture_size ||
      desc.height > max_texture_size) {
    return core::ErrorCode::invalid_argument;
  }
  const std::uint64_t expected_bytes =
      static_cast<std::uint64_t>(desc.width) * static_cast<std::uint64_t>(desc.height) * 4ULL;
  if (static_cast<std::uint64_t>(desc.rgba8_pixels.size()) != expected_bytes) {
    return core::ErrorCode::invalid_argument;
  }
  return core::ErrorCode::none;
}

constexpr bool should_use_hardware_srgb_decode(const StaticTextureDesc& desc) noexcept {
  return desc.color_mode == StaticTextureColorMode::working_color &&
         desc.target_working_color.transfer == TransferFunction::linear;
}

inline core::ErrorCode validate_custom_shader_output(const TextureDescriptor& out_desc,
                                                     const ColorInfo& output_color,
                                                     std::uint32_t max_texture_size) noexcept {
  if (out_desc.width == 0 || out_desc.height == 0 || out_desc.width > max_texture_size ||
      out_desc.height > max_texture_size) {
    return core::ErrorCode::invalid_argument;
  }
  if (!is_supported_custom_shader_output_format(out_desc.format)) {
    return core::ErrorCode::unsupported_format;
  }
  if (out_desc.kind != TextureKind::native_texture && out_desc.kind != TextureKind::cpu_buffer) {
    return core::ErrorCode::unsupported_format;
  }
  if (out_desc.kind == TextureKind::cpu_buffer && out_desc.format == PixelFormat::rgba16f) {
    return core::ErrorCode::unsupported_format;
  }
  if (output_color.hdr()) {
    return core::ErrorCode::unsupported_format;
  }
  return core::ErrorCode::none;
}

inline ColorInfo normalize_custom_shader_output_color(const ColorInfo& requested,
                                                      PixelFormat out_format) noexcept {
  ColorInfo color = requested;
  color.alpha = AlphaMode::premultiplied;
  if (out_format == PixelFormat::rgba16f) {
    color.bit_depth = BitDepth::float16;
    if (color.transfer == TransferFunction::unspecified) {
      color.transfer = TransferFunction::linear;
    }
  }
  return color;
}

}  // namespace yacut::hal
