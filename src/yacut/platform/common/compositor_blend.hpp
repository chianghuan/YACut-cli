// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Metal 与 Vulkan 合成器共用的混合模式判定与 uniform/push-constant 打包辅助函数（纯头，无平台依赖）。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "yacut/hal/renderer.hpp"

namespace yacut::platform::common {

inline constexpr bool is_programmable_blend(hal::BlendMode mode) noexcept {
  return mode == hal::BlendMode::overlay || mode == hal::BlendMode::soft_light;
}

inline constexpr std::size_t fixed_blend_index(hal::BlendMode mode) noexcept {
  switch (mode) {
    case hal::BlendMode::add:
      return 1U;
    case hal::BlendMode::multiply:
      return 2U;
    case hal::BlendMode::screen:
      return 3U;
    case hal::BlendMode::source_over:
    default:
      return 0U;
  }
}

inline constexpr std::uint32_t programmable_blend_mode_id(hal::BlendMode mode) noexcept {
  return (mode == hal::BlendMode::overlay) ? 0U : 1U;
}

inline constexpr bool is_linear_working_color(const hal::TextureDescriptor& out_desc,
                                              const hal::ColorInfo& output_color) noexcept {
  return (output_color.transfer == hal::TransferFunction::linear) ||
         (out_desc.format == hal::PixelFormat::rgba16f &&
          output_color.transfer == hal::TransferFunction::unspecified);
}

inline bool try_clamp_crop_rect(const std::array<float, 4>& raw,
                                std::array<float, 4>& out) noexcept {
  out[0] = std::clamp(raw[0], 0.0F, 1.0F);
  out[1] = std::clamp(raw[1], 0.0F, 1.0F);
  out[2] = std::clamp(raw[2], 0.0F, 1.0F);
  out[3] = std::clamp(raw[3], 0.0F, 1.0F);
  return out[2] > out[0] && out[3] > out[1];
}

template <typename Uniforms>
inline void fill_compose_uniforms(Uniforms& u, const hal::RenderLayer& layer,
                                  std::uint32_t src_width, std::uint32_t src_height,
                                  hal::AlphaMode src_alpha, std::uint32_t dst_width,
                                  std::uint32_t dst_height,
                                  const std::array<float, 4>& crop) noexcept {
  for (int i = 0; i < 4; ++i) {
    u.col0[i] = layer.transform[static_cast<std::size_t>(0 + i)];
    u.col1[i] = layer.transform[static_cast<std::size_t>(4 + i)];
    u.col2[i] = layer.transform[static_cast<std::size_t>(8 + i)];
    u.col3[i] = layer.transform[static_cast<std::size_t>(12 + i)];
  }
  u.src_size[0] = static_cast<float>(src_width);
  u.src_size[1] = static_cast<float>(src_height);
  u.dst_size[0] = static_cast<float>(dst_width);
  u.dst_size[1] = static_cast<float>(dst_height);
  u.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
  u.multiply_mode = (layer.blend == hal::BlendMode::multiply) ? 1U : 0U;
  u.src_is_straight = (src_alpha == hal::AlphaMode::straight) ? 1U : 0U;
  u.pad1 = 0U;
  u.crop_rect[0] = crop[0];
  u.crop_rect[1] = crop[1];
  u.crop_rect[2] = crop[2];
  u.crop_rect[3] = crop[3];
}

template <typename BlendUniforms>
inline bool try_fill_compose_blend_uniforms(BlendUniforms& bu, const hal::RenderLayer& layer,
                                            std::uint32_t src_width, std::uint32_t src_height,
                                            hal::AlphaMode src_alpha, std::uint32_t dst_width,
                                            std::uint32_t dst_height, bool is_linear_working,
                                            const std::array<float, 4>& crop) noexcept {
  const float m00 = layer.transform[0];
  const float m10 = layer.transform[1];
  const float m01 = layer.transform[4];
  const float m11 = layer.transform[5];
  const float tx = layer.transform[12];
  const float ty = layer.transform[13];
  const float det = m00 * m11 - m01 * m10;
  if (std::abs(det) < 1e-8F) {
    return false;
  }
  const float inv_det = 1.0F / det;

  bu.inv_mat[0] = m11 * inv_det;
  bu.inv_mat[1] = -m01 * inv_det;
  bu.inv_mat[2] = -m10 * inv_det;
  bu.inv_mat[3] = m00 * inv_det;
  bu.translate[0] = tx;
  bu.translate[1] = ty;
  bu.src_size[0] = static_cast<float>(src_width);
  bu.src_size[1] = static_cast<float>(src_height);
  bu.dst_size[0] = static_cast<float>(dst_width);
  bu.dst_size[1] = static_cast<float>(dst_height);
  bu.opacity = std::clamp(layer.opacity, 0.0F, 1.0F);
  bu.blend_mode = programmable_blend_mode_id(layer.blend);
  bu.src_is_straight = (src_alpha == hal::AlphaMode::straight) ? 1U : 0U;
  bu.is_linear = is_linear_working ? 1U : 0U;
  bu.pad0[0] = 0.0F;
  bu.pad0[1] = 0.0F;
  bu.crop_rect[0] = crop[0];
  bu.crop_rect[1] = crop[1];
  bu.crop_rect[2] = crop[2];
  bu.crop_rect[3] = crop[3];
  return true;
}

}  // namespace yacut::platform::common
