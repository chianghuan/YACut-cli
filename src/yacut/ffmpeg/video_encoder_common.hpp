// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 软/硬视频编码器内部共享辅助工具：仅供 src/yacut/ffmpeg/*.cpp 使用，禁止被公开头包含。

#include <cstdint>
#include <span>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
}

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/ffmpeg/parameter_sets.hpp"
#include "yacut/hal/encoded_packet.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::ffmpeg {

// 判断比特流是否以 AnnexB 起始码（00 00 01 或 00 00 00 01）开头。
bool is_annexb_start(std::span<const std::uint8_t> bytes) noexcept;

// 校验待编码的 CPU 缓冲视频帧（格式限定为 bgra8 / rgba8 / nv12 / p010，尺寸须精确匹配）。
core::Expected<const hal::GpuTexture*> validate_cpu_video_frame(
    const core::FrameRef& frame, std::uint32_t expected_width,
    std::uint32_t expected_height) noexcept;

// 将 CPU 纹理（bgra8 / rgba8 / nv12 / p010）打包写入目标 AVFrame
// （支持 YUV420P / NV12 / P010LE / YUV420P10LE / YUV422P10LE，零 libswscale）。
core::Status pack_cpu_texture_to_avframe(const hal::GpuTexture& texture,
                                         const hal::ColorInfo& color, AVFrame* dst) noexcept;

// 按配置设置 AVCodecContext 的 GOP 长度与最大 B 帧数。
void apply_gop_and_bframes(AVCodecContext* ctx, const hal::VideoEncoderConfig& config,
                           bool force_all_intra = false, bool force_no_bframes = false) noexcept;

// 提取 AVCodecContext 打开后生成的 GLOBAL_HEADER extradata：
// H.264 / HEVC 解析进 ParameterSetStore，其余编码原样拷贝至 raw_extradata。
bool extract_encoder_extradata(const AVCodecContext* ctx, hal::VideoCodec codec,
                               ParameterSetStore& parameter_sets,
                               std::vector<std::uint8_t>& raw_extradata);

// 给待编码 AVFrame 写入 PTS / duration / 色彩元数据并送入编码器。
core::Status stamp_and_send_frame(AVCodecContext* ctx, AVFrame* frame, std::int64_t pts_ticks,
                                  std::int64_t frame_duration_ticks) noexcept;

// 从编码器同步取出一个压缩包并转换为 hal::EncodedPacket。
core::Expected<hal::EncodedPacket> receive_encoded_packet(
    AVCodecContext* ctx, AVPacket* scratch_packet, hal::VideoCodec codec,
    const hal::ExportVideoTimeBase& time_base);

// 构造供容器封装使用的 VideoStreamParams。
hal::VideoStreamParams build_video_stream_params(const hal::VideoEncoderConfig& config,
                                                 const hal::ExportVideoTimeBase& time_base,
                                                 const hal::ColorInfo& effective_color,
                                                 const ParameterSetStore& parameter_sets,
                                                 const std::vector<std::uint8_t>& raw_extradata);

}  // namespace yacut::ffmpeg
