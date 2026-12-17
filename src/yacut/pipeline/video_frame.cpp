// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/pipeline/video_frame.hpp"

#include <cstddef>

namespace yacut::pipeline {

namespace {

// 色度平面在半采样布局下的尺寸：420 水平与垂直各半，422 仅水平减半，444 全采样。
std::uint32_t chroma_shift_y(hal::PixelFormat layout) noexcept {
  return (layout == hal::PixelFormat::yuv420p || layout == hal::PixelFormat::yuva420p ||
          layout == hal::PixelFormat::yuv420p10le || layout == hal::PixelFormat::yuva420p10le ||
          layout == hal::PixelFormat::nv12 || layout == hal::PixelFormat::p010)
             ? 1U
             : 0U;
}

bool is_semi_planar(hal::PixelFormat layout) noexcept {
  return layout == hal::PixelFormat::nv12 || layout == hal::PixelFormat::p010 ||
         layout == hal::PixelFormat::p210 || layout == hal::PixelFormat::p410;
}

std::size_t half_up(std::uint32_t value) noexcept {
  return (static_cast<std::size_t>(value) + 1U) / 2U;
}

}  // namespace

bool is_rgb_layout(hal::PixelFormat layout) noexcept {
  return layout == hal::PixelFormat::rgba8 || layout == hal::PixelFormat::bgra8 ||
         layout == hal::PixelFormat::rgb10a2 || layout == hal::PixelFormat::rgba16f;
}

bool is_yuva_layout(hal::PixelFormat layout) noexcept {
  return layout == hal::PixelFormat::yuva420p || layout == hal::PixelFormat::yuva422p ||
         layout == hal::PixelFormat::yuva444p || layout == hal::PixelFormat::yuva420p10le ||
         layout == hal::PixelFormat::yuva422p10le || layout == hal::PixelFormat::yuva444p10le;
}

bool has_alpha_layout(hal::PixelFormat layout) noexcept {
  return is_rgb_layout(layout) || is_yuva_layout(layout);
}

bool is_10bit_layout(hal::PixelFormat layout) noexcept {
  return layout == hal::PixelFormat::p010 || layout == hal::PixelFormat::p210 ||
         layout == hal::PixelFormat::p410 || layout == hal::PixelFormat::yuv420p10le ||
         layout == hal::PixelFormat::yuv422p10le || layout == hal::PixelFormat::yuv444p10le ||
         layout == hal::PixelFormat::yuva420p10le || layout == hal::PixelFormat::yuva422p10le ||
         layout == hal::PixelFormat::yuva444p10le;
}

std::size_t bytes_per_sample(hal::PixelFormat layout) noexcept {
  if (layout == hal::PixelFormat::rgba16f || is_10bit_layout(layout)) {
    return 2U;
  }
  return 1U;
}

bool is_8bit_layout(const hal::ColorInfo& color) noexcept {
  return color.bit_depth == hal::BitDepth::unknown || color.bit_depth == hal::BitDepth::bit8;
}

std::size_t plane_count(hal::PixelFormat layout) noexcept {
  if (layout == hal::PixelFormat::unknown) {
    return 0U;
  }
  if (is_rgb_layout(layout)) {
    return 1U;
  }
  if (is_semi_planar(layout)) {
    return 2U;
  }
  return is_yuva_layout(layout) ? 4U : 3U;
}

std::size_t plane_width(const VideoFrameFormat& format, std::size_t plane) noexcept {
  if (format.layout == hal::PixelFormat::unknown) {
    return 0U;
  }
  if (plane == 0 || plane == 3) {
    return format.width;
  }
  if (format.layout == hal::PixelFormat::yuv444p || format.layout == hal::PixelFormat::yuva444p ||
      format.layout == hal::PixelFormat::yuv444p10le ||
      format.layout == hal::PixelFormat::yuva444p10le || format.layout == hal::PixelFormat::p410) {
    return format.width;
  }
  // 420 / 422 / nv12 / p010 / p210 的色度水平减半；交错分量字节宽在 row_bytes 中体现。
  return half_up(format.width);
}

std::size_t plane_height(const VideoFrameFormat& format, std::size_t plane) noexcept {
  if (format.layout == hal::PixelFormat::unknown) {
    return 0U;
  }
  if (plane == 0 || plane == 3) {
    return format.height;
  }
  if (chroma_shift_y(format.layout) == 0) {
    return format.height;
  }
  return half_up(format.height);
}

std::size_t plane_row_bytes(const VideoFrameFormat& format, std::size_t plane) noexcept {
  if (format.layout == hal::PixelFormat::unknown) {
    return 0U;
  }
  const std::size_t bps = bytes_per_sample(format.layout);
  if (plane == 0) {
    if (format.layout == hal::PixelFormat::rgba16f) {
      return static_cast<std::size_t>(format.width) * 8U;
    }
    return is_rgb_layout(format.layout) ? static_cast<std::size_t>(format.width) * 4U
                                        : static_cast<std::size_t>(format.width) * bps;
  }
  if (is_semi_planar(format.layout)) {
    return plane_width(format, plane) * 2U * bps;
  }
  return plane_width(format, plane) * bps;
}

std::size_t plane_size(const VideoFrameFormat& format, std::size_t plane) noexcept {
  return plane_row_bytes(format, plane) * plane_height(format, plane);
}

std::size_t plane_offset(const VideoFrameFormat& format, std::size_t plane) noexcept {
  std::size_t offset = 0;
  for (std::size_t index = 0; index < plane; ++index) {
    offset += plane_size(format, index);
  }
  return offset;
}

std::size_t frame_byte_size(const VideoFrameFormat& format) noexcept {
  const std::size_t count = plane_count(format.layout);
  std::size_t total = 0;
  for (std::size_t plane = 0; plane < count; ++plane) {
    total += plane_size(format, plane);
  }
  return total;
}

}  // namespace yacut::pipeline
