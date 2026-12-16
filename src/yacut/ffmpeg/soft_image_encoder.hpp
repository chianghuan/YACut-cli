// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 软图片编码器（hal::IImageEncoder 的跨平台默认实现）：
//
// - PNG：走 libavcodec AV_CODEC_ID_PNG（RGBA8，完整保留透明通道）；
// - JPEG：走 libavcodec AV_CODEC_ID_MJPEG（YUVJ420P，支持质量参数）；
// - WebP：优先走 libavcodec libwebp（有损/无损均保留 Alpha），无 libwebp 时回落内置 RFC 9649 无损 VP8L；
// - BMP：无压缩 32-bit BGRA（零外部开销，保留 Alpha）；
// - YUV420P：原生 BT.709 / BT.601 平面字节流（Y + U + V），不依赖 libswscale；
// - 文件落盘采用同目录 .part 临时文件 + 原子重命名。

#include <string_view>
#include <vector>

#include "yacut/hal/image_encoder.hpp"

namespace yacut::ffmpeg {

class FFmpegSoftImageEncoder final : public hal::IImageEncoder {
 public:
  FFmpegSoftImageEncoder() = default;
  ~FFmpegSoftImageEncoder() override = default;

  std::string_view name() const noexcept override { return "ffmpeg_soft_image_encoder"; }

  core::Expected<std::vector<std::uint8_t>> encode_to_memory(
      const hal::ImageInput& image, const hal::ImageEncodeOptions& options = {}) override;

  core::Status encode_to_file(const hal::ImageInput& image, std::string_view path,
                              const hal::ImageEncodeOptions& options = {}) override;

  // 纯 C++ RFC 9649 无损 VP8L WebP 兜底编码器（无 libwebp 依赖时自动回落，同时供单测验证）。
  static core::Expected<std::vector<std::uint8_t>> encode_webp_vp8l_builtin(
      const hal::ImageInput& image);
};

}  // namespace yacut::ffmpeg
