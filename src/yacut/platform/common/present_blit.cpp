// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/common/present_blit.hpp"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace yacut::platform::common {
namespace {

constexpr std::uint32_t kOpaqueBlackBgra = 0xFF000000U;

inline std::uint32_t swap_rb_u32(std::uint32_t px) noexcept {
  return (px & 0xFF00FF00U) | ((px & 0x000000FFU) << 16) | ((px & 0x00FF0000U) >> 16);
}

}  // namespace

bool blit_present_bgra(const std::uint8_t* source, std::uint32_t src_width,
                       std::uint32_t src_height, bool swap_red_blue,
                       std::uint32_t viewport_width, std::uint32_t viewport_height,
                       const core::PresentMapping& mapping,
                       std::vector<std::uint8_t>& out_bgra) {
  const core::PresentRect& src_rect = mapping.src;
  const core::PresentRect& dst_rect = mapping.dst;

  // 1:1 满视口 BGRA 直通：跳过整帧清黑与最近邻缩放拷贝。
  if (!swap_red_blue && src_rect.x == 0 && src_rect.y == 0 && src_rect.width == src_width &&
      src_rect.height == src_height && dst_rect.x == 0 && dst_rect.y == 0 &&
      dst_rect.width == viewport_width && dst_rect.height == viewport_height &&
      src_width == viewport_width && src_height == viewport_height) {
    return false;
  }

  const std::size_t viewport_bytes =
      static_cast<std::size_t>(viewport_width) * viewport_height * 4U;
  if (out_bgra.size() != viewport_bytes) {
    out_bgra.resize(viewport_bytes);
  }
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(out_bgra.data());

  // 仅填充未被画面覆盖的上下/左右黑边区域，避免全视口冗余写零。
  if (dst_rect.y > 0) {
    std::fill_n(dst_u32, static_cast<std::size_t>(dst_rect.y) * viewport_width, kOpaqueBlackBgra);
  }
  const std::uint32_t bottom_y = dst_rect.y + dst_rect.height;
  if (bottom_y < viewport_height) {
    std::fill_n(dst_u32 + static_cast<std::size_t>(bottom_y) * viewport_width,
                static_cast<std::size_t>(viewport_height - bottom_y) * viewport_width,
                kOpaqueBlackBgra);
  }

  // 预计算水平采样查表，消除内层循环每像素 64 位整数除法。
  std::vector<std::uint32_t> src_x_table(dst_rect.width);
  const std::uint64_t sample_w = src_rect.width;
  const std::uint64_t sample_h = src_rect.height;
  for (std::uint32_t column = 0; column < dst_rect.width; ++column) {
    const std::uint32_t offset_x =
        static_cast<std::uint32_t>(static_cast<std::uint64_t>(column) * sample_w / dst_rect.width);
    src_x_table[column] = std::min<std::uint32_t>(src_rect.x + offset_x, src_width - 1U);
  }

  const auto* src_u32 = reinterpret_cast<const std::uint32_t*>(source);
  const std::uint32_t right_x = dst_rect.x + dst_rect.width;
  for (std::uint32_t row = 0; row < dst_rect.height; ++row) {
    std::uint32_t* row_dst =
        dst_u32 + static_cast<std::size_t>(dst_rect.y + row) * viewport_width;
    if (dst_rect.x > 0) {
      std::fill_n(row_dst, dst_rect.x, kOpaqueBlackBgra);
    }
    if (right_x < viewport_width) {
      std::fill_n(row_dst + right_x, viewport_width - right_x, kOpaqueBlackBgra);
    }
    const std::uint32_t offset_y =
        static_cast<std::uint32_t>(static_cast<std::uint64_t>(row) * sample_h / dst_rect.height);
    const std::uint32_t source_y = std::min<std::uint32_t>(src_rect.y + offset_y, src_height - 1U);
    const std::uint32_t* row_src = src_u32 + static_cast<std::size_t>(source_y) * src_width;
    std::uint32_t* out = row_dst + dst_rect.x;
    if (!swap_red_blue) {
      for (std::uint32_t column = 0; column < dst_rect.width; ++column) {
        out[column] = row_src[src_x_table[column]];
      }
    } else {
      for (std::uint32_t column = 0; column < dst_rect.width; ++column) {
        out[column] = swap_rb_u32(row_src[src_x_table[column]]);
      }
    }
  }
  return true;
}

}  // namespace yacut::platform::common
