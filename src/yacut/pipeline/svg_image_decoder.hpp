// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台 SVG 矢量图片解码器（基于裁剪版 Google Skia SkSVGDOM + CSS <style> 属性预展开器）：
// - 实现 hal::IImageDecoder 契约，输出直通 Alpha 的 BGRA8（TransferFunction::srgb）；
// - 支持按 ImageDecodeOptions 目标尺寸上限矢量栅格化，不产生位图放大锯齿；
// - 提供 probe_svg_file() 供 media_probe 快速探测 SVG 固有尺寸与元数据。

#include <cstdint>
#include <optional>
#include <string_view>

#include "yacut/core/error.hpp"
#include "yacut/hal/image_decoder.hpp"

namespace yacut::pipeline {

inline constexpr std::string_view kSvgImageDecoderName = "skia_svg_image_decoder";

struct SvgProbeInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint64_t file_size_bytes = 0;
};

// 快速探测本地文件是否为有效 SVG 并返回其固有尺寸与文件大小；非 SVG 返回 std::nullopt。
std::optional<SvgProbeInfo> probe_svg_file(std::string_view path);

class SvgImageDecoder final : public hal::IImageDecoder {
 public:
  SvgImageDecoder() = default;
  ~SvgImageDecoder() override = default;

  std::string_view name() const noexcept override { return kSvgImageDecoderName; }

  core::Expected<hal::DecodedImage> decode_file(
      std::string_view path, const hal::ImageDecodeOptions& options = {}) override;
};

}  // namespace yacut::pipeline
