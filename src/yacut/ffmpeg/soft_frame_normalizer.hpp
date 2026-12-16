// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 软解帧像素格式映射、直通平面拷贝与边缘格式高精度归一化工具（零 libswscale 依赖）：
// 仅供 src/yacut/ffmpeg/*.cpp 使用，禁止被公开头包含。

#include <cstdint>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "yacut/ffmpeg/soft_video_decoder.hpp"
#include "yacut/hal/video_decoder.hpp"

namespace yacut::ffmpeg {

// 是否可直接拷贝平面（零转换）；YUVJ* 与对应 YUV* 字节布局一致，范围由 ColorInfo::range=full 携带。
bool map_direct_av_format(int format, YuvFormat& out) noexcept;

// 将非直通 8-bit 及 10/12/16-bit 边缘格式映射到核心原生输出格式。
bool map_normalized_av_format(int format, YuvFormat& out) noexcept;

bool is_rgb_output_format(YuvFormat format) noexcept;
bool is_10bit_output_format(YuvFormat format) noexcept;
bool is_alpha_av_format(int format) noexcept;

AVPixelFormat av_format_of(YuvFormat format) noexcept;
hal::DecodedPixelFormat decoded_pixel_format_of(YuvFormat format) noexcept;

// AVCodecContext::get_format 回调：优先零转换软解格式，其次支持高精度归一化的格式，跳过 HWACCEL。
AVPixelFormat select_supported_pixel_format(AVCodecContext* context, const AVPixelFormat* formats);

// 拷贝直通平面并去掉 AVFrame::linesize 行对齐填充；无填充时按整平面一次 memcpy。
void copy_planes(const AVFrame& frame, const YuvLayout& layout, const int (&linesizes)[4],
                 std::uint8_t* destination) noexcept;

// 将非直通 8-bit 与 10/12/16-bit 边缘像素格式高精度归一化写入目标紧凑布局（零 libswscale）。
bool normalize_frame_to_layout(const AVFrame& frame, const YuvLayout& layout,
                               std::uint8_t* dst) noexcept;

}  // namespace yacut::ffmpeg
