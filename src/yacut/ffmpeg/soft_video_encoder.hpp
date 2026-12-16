// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 软件视频编码后端（支持 H.264 / HEVC）。
//
// 约束：
// 1. 本头不包含任何 libav 头文件；libav 类型只出现在 .cpp 实现文件内。
// 2. 不依赖 libswscale（LGPL/无 GPL 约束）：内部自带 BT.709/BT.601 BGRA8/RGBA8 -> YUV420P 转换。
// 3. submit_frame 接受 hal::GpuTexture（TextureKind::cpu_buffer，bgra8 或 rgba8）。
// 4. retrieve_packet 暂无可输出包返回 ErrorCode::not_ready；flush 排空后返回 ErrorCode::container_eof。

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "yacut/hal/video_encoder.hpp"

#ifndef YACUT_ALLOW_GPL_CODECS
#define YACUT_ALLOW_GPL_CODECS 1
#endif

namespace yacut::ffmpeg {

struct SoftVideoEncoderOptions {
  // 是否允许选用 GPL 软编（libx264 / libx265）。
  // 默认由构建开关 YACUT_ALLOW_GPL_CODECS 决定：
  // - 商业闭源发版（-DYACUT_ALLOW_GPL_CODECS=OFF）在编译期与运行期均禁用 libx264/libx265，
  //   仅允许 BSD/免专利软编（libsvtav1 / libopenh264）；
  // - 测试或运行期策略也可显式设 false 验证闭源分流行径。
  bool allow_gpl_codecs = (YACUT_ALLOW_GPL_CODECS != 0);
};

class FFmpegSoftVideoEncoder final : public hal::IVideoEncoder {
 public:
  explicit FFmpegSoftVideoEncoder(SoftVideoEncoderOptions options = {});
  ~FFmpegSoftVideoEncoder() override;

  FFmpegSoftVideoEncoder(const FFmpegSoftVideoEncoder&) = delete;
  FFmpegSoftVideoEncoder& operator=(const FFmpegSoftVideoEncoder&) = delete;

  hal::VideoEncoderCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::VideoEncoderConfig& config) override;
  core::Status submit_frame(const core::FrameRef& frame,
                            std::chrono::nanoseconds pts) override;
  core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                  std::uint32_t time_base_num,
                                  std::uint32_t time_base_den) override;
  core::Task<core::Expected<hal::EncodedPacket>> retrieve_packet() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;
  hal::VideoStreamParams stream_params() const override;

  // 当前已配置底层编码器名称（如 "ffmpeg-libx264" / "ffmpeg-libx265" / "ffmpeg-libsvtav1" /
  // "ffmpeg-libopenh264"），供诊断与快照回显。
  std::string_view backend_name() const noexcept override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::ffmpeg
