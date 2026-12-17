// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 紧凑像素帧布局（video-compose-export D-A）。
//
// 色彩转换、几何变换、转场与基础效果以「按平面紧排的字节」为载荷：
//   - 它是确定性参考实现，可用已知色卡与参考帧做容差验证；
//   - 不引入任何平台像素缓冲类型，便于在无 GPU 的导出/测试路径复用。
//
// 紧凑像素帧布局（支持 8-bit 与 10-bit 紧凑平面 / 半平面布局）。

#include <cstddef>
#include <cstdint>

#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::pipeline {

struct VideoFrameFormat {
  hal::PixelFormat layout = hal::PixelFormat::rgba8;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  hal::ColorInfo color;

  bool operator==(const VideoFrameFormat&) const noexcept = default;
};

bool is_rgb_layout(hal::PixelFormat layout) noexcept;
bool is_yuva_layout(hal::PixelFormat layout) noexcept;
bool has_alpha_layout(hal::PixelFormat layout) noexcept;
bool is_10bit_layout(hal::PixelFormat layout) noexcept;
std::size_t bytes_per_sample(hal::PixelFormat layout) noexcept;

// 8bit 或未声明位深判定辅助。
bool is_8bit_layout(const hal::ColorInfo& color) noexcept;

std::size_t plane_count(hal::PixelFormat layout) noexcept;
std::size_t plane_width(const VideoFrameFormat& format, std::size_t plane) noexcept;
std::size_t plane_height(const VideoFrameFormat& format, std::size_t plane) noexcept;
// 单行像素字节数（含交错分量，如 nv12 的 UV）。
std::size_t plane_row_bytes(const VideoFrameFormat& format, std::size_t plane) noexcept;
std::size_t plane_size(const VideoFrameFormat& format, std::size_t plane) noexcept;
// 平面在紧凑载荷内的起始偏移（前面的平面之和）。
std::size_t plane_offset(const VideoFrameFormat& format, std::size_t plane) noexcept;
std::size_t frame_byte_size(const VideoFrameFormat& format) noexcept;

}  // namespace yacut::pipeline
