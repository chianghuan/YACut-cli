// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 模块内部共享的轻量胶水辅助工具：仅供 src/yacut/ffmpeg/*.cpp 使用，禁止被公开头包含。

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/rational.h>
}

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/trace/trace.hpp"

namespace yacut::ffmpeg {

inline constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
inline constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};

// 将 FFmpeg 错误码格式化为可读文本。
inline std::string av_error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

// 统一记录 FFmpeg 操作失败日志（可传入显式 TraceContext 或使用默认空上下文）。
inline void log_ffmpeg_error(const core::TokenTracer& tracer, const core::TraceContext& trace,
                             const char* component, const char* operation, int error) {
  tracer.logf(core::LogLevel::error, trace, "%s: %s failed: %s", component, operation,
              av_error_text(error).c_str());
}

inline void log_ffmpeg_error(const core::TokenTracer& tracer, const char* component,
                             const char* operation, int error) {
  log_ffmpeg_error(tracer, core::TraceContext{}, component, operation, error);
}

// 从 FFmpeg AVChannelLayout 提取核心声道布局。
inline core::ChannelLayout extract_channel_layout(const AVChannelLayout& av_layout) noexcept {
  const std::uint32_t nb_channels =
      av_layout.nb_channels > 0 ? static_cast<std::uint32_t>(av_layout.nb_channels) : 0U;
  if (nb_channels == 0) {
    return core::ChannelLayout{};
  }
  if (av_layout.order == AV_CHANNEL_ORDER_NATIVE && av_layout.u.mask != 0) {
    return core::ChannelLayout{nb_channels, av_layout.u.mask};
  }
  return core::ChannelLayout::default_for_channels(nb_channels);
}

// 将核心声道布局写入 FFmpeg AVChannelLayout。
inline void set_av_channel_layout(core::ChannelLayout layout, AVChannelLayout& out) noexcept {
  av_channel_layout_uninit(&out);
  const std::uint64_t mask = layout.effective_mask();
  if (mask != 0 && av_channel_layout_from_mask(&out, mask) == 0) {
    return;
  }
  av_channel_layout_default(&out, static_cast<int>(layout.channels));
}

// 读取 AVDictionary 中指定键的字符串值；缺失或为空返回空串。
inline std::string dict_value(const AVDictionary* dict, const char* key) {
  if (dict == nullptr || key == nullptr) {
    return {};
  }
  const AVDictionaryEntry* entry = av_dict_get(dict, key, nullptr, 0);
  return (entry != nullptr && entry->value != nullptr) ? std::string(entry->value) : std::string{};
}

// ISO 639-2 有「书目用(B)」与「术语用(T)」两套三字母代码（如 chi/zho、ger/deu）。
// 不同 FFmpeg 版本在 muxer 侧可能写出任一套，这里统一归一化为术语用(T)，
// 避免同一素材因 FFmpeg 版本不同而解析出不同语言标记。
inline std::string normalize_language_tag(std::string tag) {
  static constexpr std::pair<std::string_view, std::string_view> kToTerminological[] = {
      {"alb", "sqi"}, {"arm", "hye"}, {"baq", "eus"}, {"bur", "mya"}, {"chi", "zho"},
      {"cze", "ces"}, {"dut", "nld"}, {"fre", "fra"}, {"geo", "kat"}, {"ger", "deu"},
      {"gre", "ell"}, {"ice", "isl"}, {"mac", "mkd"}, {"mao", "mri"}, {"may", "msa"},
      {"per", "fas"}, {"rum", "ron"}, {"scc", "srp"}, {"scr", "hrv"}, {"slo", "slk"},
      {"tib", "bod"}, {"wel", "cym"},
  };
  std::string lower = tag;
  for (char& ch : lower) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  for (const auto& [from, to] : kToTerminological) {
    if (lower == from) {
      return std::string(to);
    }
  }
  return tag;
}

// 将纳秒时间戳按最近舍入换算到目标 AVRational 时间基 ticks。
inline std::int64_t rescale_ns_to_ticks(std::chrono::nanoseconds pts,
                                        AVRational dst_time_base) noexcept {
  return av_rescale_q_rnd(pts.count(), kNanosecondsTimeBase, dst_time_base, AV_ROUND_NEAR_INF);
}

// 将源时间基 ticks 换算到目标时间基 ticks（当源时间基为 1/dst_timescale 时走零换算快路径）。
inline std::int64_t rescale_pts_ticks(std::int64_t pts_ticks, std::uint32_t src_num,
                                      std::uint32_t src_den, std::uint32_t dst_timescale,
                                      AVRational dst_time_base) noexcept {
  if (src_num == 1U && src_den == dst_timescale) {
    return pts_ticks;
  }
  return av_rescale_q_rnd(
      pts_ticks, AVRational{static_cast<int>(src_num), static_cast<int>(src_den)}, dst_time_base,
      AV_ROUND_NEAR_INF);
}

// 向视频编码器发送 EOF 冲刷信号并统一映射错误码。
inline core::Status flush_video_encoder_context(AVCodecContext* ctx) noexcept {
  const int sent = avcodec_send_frame(ctx, nullptr);
  if (sent < 0 && sent != AVERROR_EOF) {
    return core::ErrorCode::encode_failed;
  }
  return {};
}

// 估算视频编码器管线延迟（按帧时长与 B 帧缓冲深度）。
inline std::chrono::nanoseconds estimate_video_encoder_latency(
    std::uint32_t fps_numerator, std::uint32_t fps_denominator, const AVCodecContext* ctx,
    std::int64_t min_delay_frames) noexcept {
  if (fps_numerator == 0) {
    return std::chrono::nanoseconds::zero();
  }
  const std::int64_t frame_ns =
      kNanosecondsPerSecond * static_cast<std::int64_t>(fps_denominator) /
      static_cast<std::int64_t>(fps_numerator);
  const std::int64_t delay_frames =
      (ctx != nullptr && ctx->max_b_frames > 0) ? (ctx->max_b_frames + 2) : min_delay_frames;
  return std::chrono::nanoseconds{frame_ns * delay_frames};
}

}  // namespace yacut::ffmpeg
