// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 零第三方依赖的 Animated WebP（RIFF VP8X / ANIM / ANMF）容器解析与画布合成器：
// - FFmpeg 内置 webp 解码器不支持 ANMF 动图（返回 AVERROR_PATCHWELCOME）；
// - 本模块自行解析 RIFF 块，将每帧 ANMF 子码流封装为合法单帧 WebP 交由内置 AV_CODEC_ID_WEBP 解码，
//   并在持久 RGBA8 画布上精确执行 Porter-Duff Alpha 混合（blend）与背景处置（dispose）；
// - 本头不暴露任何 <libav*> 类型。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/core/runtime/keyframe_index.hpp"

namespace yacut::ffmpeg {

struct AnimatedWebPInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t frame_count = 0;
  std::uint16_t loop_count = 0;
  bool has_alpha = false;
  std::chrono::nanoseconds duration{0};
  core::RationalFps fps{0, 1};
};

struct AnimatedWebPFrame {
  std::vector<std::uint8_t> rgba;  // 紧凑直通 RGBA8（width * height * 4）
  std::chrono::nanoseconds pts{0};
  std::chrono::nanoseconds duration{0};
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// 快速头部嗅探：校验 RIFF + WEBP + VP8X(Animation 标志 0x02) + 至少 1 个 ANMF 块。
bool is_animated_webp_file(std::string_view path) noexcept;

// 仅解析容器头与帧元数据（不解码像素），供 probe_file / probe_media 使用。
core::Expected<AnimatedWebPInfo> probe_animated_webp(std::string_view path);

class AnimatedWebPReader {
 public:
  AnimatedWebPReader();
  ~AnimatedWebPReader();

  AnimatedWebPReader(const AnimatedWebPReader&) = delete;
  AnimatedWebPReader& operator=(const AnimatedWebPReader&) = delete;

  core::Expected<AnimatedWebPInfo> open(std::string_view path);
  void close() noexcept;

  bool is_open() const noexcept;
  const AnimatedWebPInfo& info() const noexcept;
  std::size_t frame_count() const noexcept;

  // 解码并合成下一帧完整画布；到达末尾返回 ErrorCode::container_eof。
  core::Expected<AnimatedWebPFrame> next_frame();

  // 定位到覆盖 target 时刻的帧（从第 0 帧精确重建画布混合与处置状态）。
  core::Status seek(std::chrono::nanoseconds target);

  // 返回所有帧的关键帧索引（每帧输出均已是完整合成画布，支持任意帧精确跳转）。
  std::vector<core::Keyframe> keyframes() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
