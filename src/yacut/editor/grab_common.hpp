// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// YACutGrabber 与 MediaGrabber 共用的内部批量控制、GPU 回读/重采样、文件编码与网格拼图助手。

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/hal/image_encoder.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor::detail {

struct GrabBatchSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  bool cancel_requested = false;
  core::Status failure_status{};
};

// 生成批量导出图片路径：<output_dir>/<prefix><04zu><ext>。
std::string format_batch_image_path(std::string_view output_dir, std::string_view prefix,
                                    std::size_t index, std::string_view ext);

hal::ImageEncodeOptions make_image_encode_options(
    hal::ImageEncodeFormat format, int jpeg_quality, int webp_quality, bool webp_lossless,
    std::optional<hal::ColorInfo> color = std::nullopt) noexcept;

hal::ImageInput make_image_input(const GrabbedFrame& frame) noexcept;

// 从 GPU 纹理（或 CPU 纹理）回读为紧密 BGRA8，并在尺寸不同时一步重采样至 target_size。
core::Status readback_or_copy_bgra_frame(hal::IGpuContext& gpu_ctx, const core::FrameRef& frame,
                                         std::uint32_t src_w, std::uint32_t src_h,
                                         GrabSize target_size, core::FillMode fill_mode,
                                         GrabbedFrame& out,
                                         std::vector<std::uint8_t>& readback_scratch);

// 将同一去重时间戳组的解码结果分发给该组全部原始请求下标（最后一个槽位移动避免多余拷贝）。
core::Status dispatch_batch_group_items(const std::vector<GrabRequestSlot>& requests,
                                        GrabbedFrame frame, GrabBatchSignal& signal,
                                        const GrabBatchItemCallback& on_item,
                                        std::size_t& completed_items);

// 解析网格拼图采样时间戳列表：非空时原样返回，否则按 [start, end) 均匀采样 columns * rows 帧。
core::Expected<std::vector<std::chrono::nanoseconds>> resolve_contact_sheet_timestamps(
    const std::vector<std::chrono::nanoseconds>& requested, std::chrono::nanoseconds start,
    std::chrono::nanoseconds end, std::chrono::nanoseconds duration, std::uint32_t columns,
    std::uint32_t rows);

struct ContactSheetSpec {
  std::uint32_t columns = 4;
  std::uint32_t rows = 4;
  std::uint32_t cell_width = 320;
  std::uint32_t cell_height = 0;
  std::uint32_t padding = 4;
  bool draw_timecode = true;
  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::jpeg;
  int jpeg_quality = 88;
  int webp_quality = 85;
  bool webp_lossless = false;
};

// 网格拼图画布：封装网格尺寸计算、深灰底初始化、单格贴图/时间码绘制与原子编码落盘。
class ContactSheetCanvas {
 public:
  static core::Expected<ContactSheetCanvas> create(const ContactSheetSpec& spec,
                                                   std::uint32_t source_width,
                                                   std::uint32_t source_height,
                                                   std::size_t item_count);

  GrabSize cell_size() const noexcept { return cell_size_; }

  void blit_cells(const std::vector<GrabRequestSlot>& requests, const GrabbedFrame& frame,
                  std::chrono::nanoseconds badge_pts, bool draw_timecode) noexcept;

  core::Status save(const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
                    std::string_view output_path, const ContactSheetSpec& spec) const;

 private:
  GrabSize cell_size_{};
  std::uint32_t cols_ = 0;
  std::uint32_t pad_ = 0;
  std::uint32_t sheet_w_ = 0;
  std::uint32_t sheet_h_ = 0;
  std::vector<std::uint8_t> pixels_;
};

}  // namespace yacut::editor::detail
