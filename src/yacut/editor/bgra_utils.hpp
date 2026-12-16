// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// editor 内部共用的 BGRA 重采样与图片编码器回落助手，消除 exporter / grabber / media_extract 间重复代码。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/hal/image_encoder.hpp"

namespace yacut::editor::detail {

// 向下对齐到 >= 2 的偶数（视频编码 / YUV420P 尺寸约束）。
std::uint32_t align_even_min2(std::uint32_t value) noexcept;

// 四舍五入到 >= 2 的偶数。
std::uint32_t round_to_even_min2(double value) noexcept;

// 统一 BGRA8 双线性重采样（支持 FillMode::aspect_fit / aspect_fill / stretch，留边填不透明黑）。
void resample_bgra_frame(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                         std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h,
                         core::FillMode fill_mode) noexcept;

std::string image_format_extension(hal::ImageEncodeFormat fmt);

// 按优先级构造图片编码器链：指定后端 -> BackendRegistry 平台原生（WIC/ImageIO）-> FFmpeg 软编兜底。
std::vector<std::unique_ptr<hal::IImageEncoder>> create_image_encoders(
    const core::BackendRegistry* registry, std::string_view preferred = {});

// 依次尝试编码器链，遇平台后端不支持的格式（如 raw YUV420P）自动回落至 FFmpeg 软编。
core::Status encode_image_to_file(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
    const hal::ImageInput& input, std::string_view output_path,
    const hal::ImageEncodeOptions& options);

struct GrabRequestSlot {
  std::size_t request_index = 0;
  std::chrono::nanoseconds requested_pts{0};
};

struct GrabTimestampGroup {
  std::chrono::nanoseconds effective_pts{0};
  std::vector<GrabRequestSlot> requests;
};

// 对批量抓帧 pts 列表做容错钳位、升序排序与去重：
// - 负值钳位到 0；超过 duration（当 duration > 0）时钳位到 duration - 1ns；
// - 相同 effective_pts 归并为同一组，保留全部原始 (request_index, requested_pts)。
std::vector<GrabTimestampGroup> build_grab_timestamp_groups(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::chrono::nanoseconds duration);

// 格式化网格拼图时间码（MM:SS.d）。
std::string format_short_timecode(std::chrono::nanoseconds ts);

// 在 BGRA8 画布指定区域左上角绘制半透明黑底 + 5×7 点阵时间码（零字体库依赖）。
void draw_timecode_badge(std::uint8_t* canvas, std::uint32_t canvas_w, std::uint32_t canvas_h,
                         std::uint32_t origin_x, std::uint32_t origin_y, std::uint32_t max_w,
                         std::uint32_t max_h, std::string_view text) noexcept;

}  // namespace yacut::editor::detail
