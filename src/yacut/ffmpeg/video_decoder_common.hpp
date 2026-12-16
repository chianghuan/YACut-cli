// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 软/硬视频解码器内部共享辅助工具：仅供 src/yacut/ffmpeg/*.cpp 使用，禁止被公开头包含。

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_id.h>
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "yacut/hal/media_info.hpp"
#include "yacut/hal/video_decoder.hpp"

namespace yacut::ffmpeg {

struct AvPacketDeleter {
  void operator()(AVPacket* pkt) const noexcept {
    if (pkt != nullptr) {
      av_packet_free(&pkt);
    }
  }
};
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;

// 将 FFmpeg 错误码格式化为可读文本。
std::string error_text(int errnum);

// ASCII 字符串转小写。
std::string to_lower_ascii(std::string_view text);

// 将视频编码别名归一化为标准名称（h264 / hevc / av1 / vp9 / vp8 / mjpeg / mpeg4 / mpeg2video /
// vc1 / wmv3 等；未知别名原样返回小写形式）。
std::string canonical_codec_name(std::string_view name);

// 将标准编码名称映射为 FFmpeg AVCodecID（未识别返回 AV_CODEC_ID_NONE）。
AVCodecID codec_id_for_canonical(std::string_view canonical) noexcept;

// 将参数集按 AnnexB 起始码拼接写入 AVCodecContext::extradata。
bool attach_annexb_extradata(AVCodecContext& context,
                             const std::vector<std::span<const std::uint8_t>>& sets);

// 将原始字节拷贝写入 AVCodecContext::extradata。
bool attach_raw_extradata(AVCodecContext& context, std::span<const std::uint8_t> bytes);

// 按是否为 NALU 码流，将 DecoderConfig 中的 parameter_sets 或 extradata 绑定至 AVCodecContext。
bool attach_decoder_extradata(AVCodecContext& context, const hal::DecoderConfig& config,
                              bool is_nalu);

// 从 AVCC/HVCC extradata 提取 NALU 长度前缀字节数（1 / 2 / 3 / 4）；未提供或无法识别时默认 4。
std::uint8_t resolve_avcc_nal_length_size(std::string_view canonical_codec,
                                          std::span<const std::uint8_t> extradata) noexcept;

// 计算长度前缀（AVCC/HVCC，1..4 字节）转 AnnexB 4 字节起始码后的输出字节数；格式非法返回 0。
std::size_t avcc_to_annexb_size(std::span<const std::uint8_t> input,
                                std::uint8_t nal_length_size = 4U) noexcept;

// 长度前缀（AVCC/HVCC，1..4 字节）→ AnnexB 4 字节起始码，直接写入目标缓冲。
// 目标缓冲容量须至少为 avcc_to_annexb_size(input, nal_length_size)。
bool avcc_to_annexb_into(std::span<const std::uint8_t> input, std::uint8_t* out,
                         std::uint8_t nal_length_size = 4U) noexcept;

// 解析 AVFrame 的呈现时间戳（优先 best_effort_timestamp，次选 pts，均无效时回退 fallback）。
std::chrono::nanoseconds resolve_frame_pts(
    const AVFrame* frame,
    std::chrono::nanoseconds fallback = std::chrono::nanoseconds{0}) noexcept;

// 提取 AVFrame 色彩属性并与配置色彩合并，未指定位深按 default_bit_depth 补全。
hal::ColorInfo populate_decoded_frame_color(const AVFrame* frame, AVPixelFormat effective_pix_fmt,
                                            const hal::ColorInfo& base_color,
                                            hal::BitDepth default_bit_depth) noexcept;

}  // namespace yacut::ffmpeg
