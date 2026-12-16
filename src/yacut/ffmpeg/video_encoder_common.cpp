// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/video_encoder_common.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
#include <libavutil/version.h>
}

#include "yacut/core/pixel_pack_utils.hpp"
#include "yacut/ffmpeg/encoded_packet.hpp"

namespace yacut::ffmpeg {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};

void pack_nv12_to_yuv420p(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                          std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  for (std::uint32_t y = 0; y < h; ++y) {
    std::memcpy(dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]),
                src + static_cast<std::size_t>(y) * w, w);
  }
  const std::uint8_t* uv_src = src + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    const std::uint8_t* uv_row = uv_src + static_cast<std::size_t>(cy) * cw * 2U;
    std::uint8_t* u_dst =
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]);
    std::uint8_t* v_dst =
        dst->data[2] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[2]);
    for (std::uint32_t cx = 0; cx < cw; ++cx) {
      u_dst[cx] = uv_row[cx * 2U + 0];
      v_dst[cx] = uv_row[cx * 2U + 1];
    }
  }
}

void pack_p010_to_yuv420p(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                          std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  const auto* y16 = reinterpret_cast<const std::uint16_t*>(src);
  for (std::uint32_t y = 0; y < h; ++y) {
    std::uint8_t* dst_row =
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]);
    const std::uint16_t* srow = y16 + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      dst_row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
    }
  }
  const auto* uv16 = y16 + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    const std::uint16_t* uv_row = uv16 + static_cast<std::size_t>(cy) * cw * 2U;
    std::uint8_t* u_dst =
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]);
    std::uint8_t* v_dst =
        dst->data[2] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[2]);
    for (std::uint32_t cx = 0; cx < cw; ++cx) {
      u_dst[cx] = static_cast<std::uint8_t>(uv_row[cx * 2U + 0] >> 8U);
      v_dst[cx] = static_cast<std::uint8_t>(uv_row[cx * 2U + 1] >> 8U);
    }
  }
}

void pack_nv12_to_nv12(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                       std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  for (std::uint32_t y = 0; y < h; ++y) {
    std::memcpy(dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]),
                src + static_cast<std::size_t>(y) * w, w);
  }
  const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 2U;
  const std::uint8_t* uv_src = src + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    std::memcpy(
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]),
        uv_src + static_cast<std::size_t>(cy) * uv_row_bytes, uv_row_bytes);
  }
}

void pack_p010_to_nv12(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                       std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  const auto* y16 = reinterpret_cast<const std::uint16_t*>(src);
  for (std::uint32_t y = 0; y < h; ++y) {
    std::uint8_t* row =
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]);
    const std::uint16_t* srow = y16 + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
    }
  }
  const std::size_t uv_elems = static_cast<std::size_t>(cw) * 2U;
  const auto* uv16 = y16 + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    std::uint8_t* row =
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]);
    const std::uint16_t* srow = uv16 + static_cast<std::size_t>(cy) * uv_elems;
    for (std::size_t x = 0; x < uv_elems; ++x) {
      row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
    }
  }
}

void pack_p010_to_p010(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                       std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  const std::size_t y_row_bytes = static_cast<std::size_t>(w) * 2U;
  for (std::uint32_t y = 0; y < h; ++y) {
    std::memcpy(dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]),
                src + static_cast<std::size_t>(y) * y_row_bytes, y_row_bytes);
  }
  const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 4U;
  const std::uint8_t* uv_src = src + y_row_bytes * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    std::memcpy(
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]),
        uv_src + static_cast<std::size_t>(cy) * uv_row_bytes, uv_row_bytes);
  }
}

void pack_nv12_to_p010(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                       std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  for (std::uint32_t y = 0; y < h; ++y) {
    auto* row = reinterpret_cast<std::uint16_t*>(
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]));
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      row[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
    }
  }
  const std::size_t uv_elems = static_cast<std::size_t>(cw) * 2U;
  const std::uint8_t* uv_src = src + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    auto* row = reinterpret_cast<std::uint16_t*>(
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]));
    const std::uint8_t* srow = uv_src + static_cast<std::size_t>(cy) * uv_elems;
    for (std::size_t x = 0; x < uv_elems; ++x) {
      row[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
    }
  }
}

void pack_p010_to_yuv420p10le(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                              std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  const auto* y16 = reinterpret_cast<const std::uint16_t*>(src);
  for (std::uint32_t y = 0; y < h; ++y) {
    auto* dst_row = reinterpret_cast<std::uint16_t*>(
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]));
    const std::uint16_t* srow = y16 + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      dst_row[x] = static_cast<std::uint16_t>(srow[x] >> 6U);
    }
  }
  const auto* uv16 = y16 + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    const std::uint16_t* uv_row = uv16 + static_cast<std::size_t>(cy) * cw * 2U;
    auto* u_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]));
    auto* v_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[2] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[2]));
    for (std::uint32_t cx = 0; cx < cw; ++cx) {
      u_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 0] >> 6U);
      v_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 1] >> 6U);
    }
  }
}

void pack_nv12_to_yuv420p10le(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                              std::uint32_t cw, std::uint32_t ch, AVFrame* dst) noexcept {
  for (std::uint32_t y = 0; y < h; ++y) {
    auto* dst_row = reinterpret_cast<std::uint16_t*>(
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]));
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      dst_row[x] = static_cast<std::uint16_t>(srow[x]) << 2U;
    }
  }
  const std::uint8_t* uv_src = src + static_cast<std::size_t>(w) * h;
  for (std::uint32_t cy = 0; cy < ch; ++cy) {
    const std::uint8_t* uv_row = uv_src + static_cast<std::size_t>(cy) * cw * 2U;
    auto* u_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[1] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[1]));
    auto* v_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[2] + static_cast<std::size_t>(cy) * static_cast<std::size_t>(dst->linesize[2]));
    for (std::uint32_t cx = 0; cx < cw; ++cx) {
      u_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 0]) << 2U;
      v_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 1]) << 2U;
    }
  }
}

void pack_p010_to_yuv422p10le(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                              std::uint32_t cw, AVFrame* dst) noexcept {
  const auto* y16 = reinterpret_cast<const std::uint16_t*>(src);
  const auto* uv16 = y16 + static_cast<std::size_t>(w) * h;
  for (std::uint32_t y = 0; y < h; ++y) {
    auto* y_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]));
    const std::uint16_t* srow = y16 + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      y_dst[x] = static_cast<std::uint16_t>(srow[x] >> 6U);
    }
    const std::uint16_t* uv_row = uv16 + static_cast<std::size_t>(y / 2U) * cw * 2U;
    auto* u_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[1] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[1]));
    auto* v_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[2] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[2]));
    for (std::uint32_t cx = 0; cx < cw; ++cx) {
      u_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 0] >> 6U);
      v_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 1] >> 6U);
    }
  }
}

void pack_nv12_to_yuv422p10le(const std::uint8_t* src, std::uint32_t w, std::uint32_t h,
                              std::uint32_t cw, AVFrame* dst) noexcept {
  const std::uint8_t* uv_src = src + static_cast<std::size_t>(w) * h;
  for (std::uint32_t y = 0; y < h; ++y) {
    auto* y_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[0]));
    const std::uint8_t* srow = src + static_cast<std::size_t>(y) * w;
    for (std::uint32_t x = 0; x < w; ++x) {
      y_dst[x] = static_cast<std::uint16_t>(srow[x]) << 2U;
    }
    const std::uint8_t* uv_row = uv_src + static_cast<std::size_t>(y / 2U) * cw * 2U;
    auto* u_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[1] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[1]));
    auto* v_dst = reinterpret_cast<std::uint16_t*>(
        dst->data[2] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst->linesize[2]));
    for (std::uint32_t cx = 0; cx < cw; ++cx) {
      u_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 0]) << 2U;
      v_dst[cx] = static_cast<std::uint16_t>(uv_row[cx * 2U + 1]) << 2U;
    }
  }
}

}  // namespace

bool is_annexb_start(std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.size() >= 4 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x00 &&
      bytes[3] == 0x01) {
    return true;
  }
  if (bytes.size() >= 3 && bytes[0] == 0x00 && bytes[1] == 0x00 && bytes[2] == 0x01) {
    return true;
  }
  return false;
}

core::Expected<const hal::GpuTexture*> validate_cpu_video_frame(
    const core::FrameRef& frame, std::uint32_t expected_width,
    std::uint32_t expected_height) noexcept {
  if (!frame.valid()) {
    return core::ErrorCode::invalid_argument;
  }
  const auto* texture = frame.as<hal::GpuTexture>();
  if (texture == nullptr || texture->native_texture == nullptr ||
      texture->kind != hal::TextureKind::cpu_buffer) {
    return core::ErrorCode::invalid_argument;
  }
  if (texture->format != hal::PixelFormat::bgra8 && texture->format != hal::PixelFormat::rgba8 &&
      texture->format != hal::PixelFormat::nv12 && texture->format != hal::PixelFormat::p010) {
    return core::ErrorCode::unsupported_format;
  }
  if (texture->width != expected_width || texture->height != expected_height) {
    return core::ErrorCode::invalid_argument;
  }
  return texture;
}

core::Status pack_cpu_texture_to_avframe(const hal::GpuTexture& texture,
                                         const hal::ColorInfo& color, AVFrame* dst) noexcept {
  if (dst == nullptr || texture.native_texture == nullptr) {
    return core::ErrorCode::encode_failed;
  }
  if (texture.format != hal::PixelFormat::bgra8 && texture.format != hal::PixelFormat::rgba8 &&
      texture.format != hal::PixelFormat::nv12 && texture.format != hal::PixelFormat::p010) {
    return core::ErrorCode::unsupported_format;
  }
  if (av_frame_make_writable(dst) < 0) {
    return core::ErrorCode::encode_failed;
  }

  const auto* src_bytes = static_cast<const std::uint8_t*>(texture.native_texture);
  const std::uint32_t w = texture.width;
  const std::uint32_t h = texture.height;
  const std::uint32_t cw = (w + 1U) / 2U;
  const std::uint32_t ch = (h + 1U) / 2U;
  const bool is_rgba = (texture.format == hal::PixelFormat::rgba8);

  switch (dst->format) {
    case AV_PIX_FMT_YUV420P:
      if (texture.format == hal::PixelFormat::nv12) {
        pack_nv12_to_yuv420p(src_bytes, w, h, cw, ch, dst);
      } else if (texture.format == hal::PixelFormat::p010) {
        pack_p010_to_yuv420p(src_bytes, w, h, cw, ch, dst);
      } else {
        core::convert_rgb32_to_yuv420p(src_bytes, w, h, is_rgba, color, dst->data[0],
                                       static_cast<std::size_t>(dst->linesize[0]), dst->data[1],
                                       static_cast<std::size_t>(dst->linesize[1]), dst->data[2],
                                       static_cast<std::size_t>(dst->linesize[2]));
      }
      return {};

    case AV_PIX_FMT_NV12:
      if (texture.format == hal::PixelFormat::nv12) {
        pack_nv12_to_nv12(src_bytes, w, h, cw, ch, dst);
      } else if (texture.format == hal::PixelFormat::p010) {
        pack_p010_to_nv12(src_bytes, w, h, cw, ch, dst);
      } else {
        core::convert_rgb32_to_nv12(src_bytes, w, h, is_rgba, color, dst->data[0],
                                    static_cast<std::size_t>(dst->linesize[0]), dst->data[1],
                                    static_cast<std::size_t>(dst->linesize[1]));
      }
      return {};

    case AV_PIX_FMT_P010LE:
      if (texture.format == hal::PixelFormat::p010) {
        pack_p010_to_p010(src_bytes, w, h, cw, ch, dst);
      } else if (texture.format == hal::PixelFormat::nv12) {
        pack_nv12_to_p010(src_bytes, w, h, cw, ch, dst);
      } else {
        core::convert_rgb32_to_p010(src_bytes, w, h, is_rgba, color, dst->data[0],
                                    static_cast<std::size_t>(dst->linesize[0]), dst->data[1],
                                    static_cast<std::size_t>(dst->linesize[1]));
      }
      return {};

    case AV_PIX_FMT_YUV420P10LE:
      if (texture.format == hal::PixelFormat::p010) {
        pack_p010_to_yuv420p10le(src_bytes, w, h, cw, ch, dst);
      } else if (texture.format == hal::PixelFormat::nv12) {
        pack_nv12_to_yuv420p10le(src_bytes, w, h, cw, ch, dst);
      } else {
        core::convert_rgb32_to_yuv420p10le(
            src_bytes, w, h, is_rgba, color, dst->data[0],
            static_cast<std::size_t>(dst->linesize[0]), dst->data[1],
            static_cast<std::size_t>(dst->linesize[1]), dst->data[2],
            static_cast<std::size_t>(dst->linesize[2]));
      }
      return {};

    case AV_PIX_FMT_YUV422P10LE:
      if (texture.format == hal::PixelFormat::p010) {
        pack_p010_to_yuv422p10le(src_bytes, w, h, cw, dst);
      } else if (texture.format == hal::PixelFormat::nv12) {
        pack_nv12_to_yuv422p10le(src_bytes, w, h, cw, dst);
      } else {
        core::convert_rgb32_to_yuv422p10le(
            src_bytes, w, h, is_rgba, color, dst->data[0],
            static_cast<std::size_t>(dst->linesize[0]), dst->data[1],
            static_cast<std::size_t>(dst->linesize[1]), dst->data[2],
            static_cast<std::size_t>(dst->linesize[2]));
      }
      return {};

    case AV_PIX_FMT_YUVA444P10LE:
      if (texture.format != hal::PixelFormat::bgra8 && texture.format != hal::PixelFormat::rgba8) {
        return core::ErrorCode::unsupported_format;
      }
      core::convert_rgb32_to_yuva444p10le(
          src_bytes, w, h, is_rgba, texture.color.alpha == hal::AlphaMode::premultiplied, color,
          dst->data[0], static_cast<std::size_t>(dst->linesize[0]), dst->data[1],
          static_cast<std::size_t>(dst->linesize[1]), dst->data[2],
          static_cast<std::size_t>(dst->linesize[2]), dst->data[3],
          static_cast<std::size_t>(dst->linesize[3]));
      return {};

    default:
      return core::ErrorCode::unsupported_format;
  }
}

void apply_gop_and_bframes(AVCodecContext* ctx, const hal::VideoEncoderConfig& config,
                           bool force_all_intra, bool force_no_bframes) noexcept {
  if (ctx == nullptr) {
    return;
  }
  const bool all_intra = force_all_intra || (config.keyframe_interval.count() == 0);
  if (all_intra) {
    ctx->gop_size = 1;
    ctx->max_b_frames = 0;
    return;
  }
  const double fps =
      static_cast<double>(config.fps_numerator) / static_cast<double>(config.fps_denominator);
  const long long gop =
      std::llround(static_cast<double>(config.keyframe_interval.count()) * fps / 1000.0);
  ctx->gop_size = static_cast<int>(std::max<long long>(1, gop));
  if (force_no_bframes || config.profile == hal::VideoProfile::h264_baseline) {
    ctx->max_b_frames = 0;
  } else if (config.max_b_frames >= 0) {
    ctx->max_b_frames = config.max_b_frames;
  } else {
    ctx->max_b_frames = 2;
  }
}

bool extract_encoder_extradata(const AVCodecContext* ctx, hal::VideoCodec codec,
                               ParameterSetStore& parameter_sets,
                               std::vector<std::uint8_t>& raw_extradata) {
  parameter_sets.clear();
  raw_extradata.clear();
  if (ctx == nullptr || ctx->extradata == nullptr || ctx->extradata_size <= 0) {
    return true;
  }
  const bool is_nalu = (codec == hal::VideoCodec::h264 || codec == hal::VideoCodec::hevc);
  if (!is_nalu) {
    raw_extradata.assign(ctx->extradata, ctx->extradata + ctx->extradata_size);
    return true;
  }
  const VideoCodec ps_codec =
      (codec == hal::VideoCodec::hevc) ? VideoCodec::hevc : VideoCodec::h264;
  const std::span<const std::uint8_t> extradata(
      ctx->extradata, static_cast<std::size_t>(ctx->extradata_size));
  return parameter_sets.parse_extradata(extradata, ps_codec).ok();
}

core::Status stamp_and_send_frame(AVCodecContext* ctx, AVFrame* frame, std::int64_t pts_ticks,
                                  std::int64_t frame_duration_ticks) noexcept {
  if (ctx == nullptr || frame == nullptr) {
    return core::ErrorCode::encode_failed;
  }
  frame->pts = pts_ticks;
#if LIBAVUTIL_VERSION_MAJOR >= 58
  frame->duration = frame_duration_ticks;
#else
  (void)frame_duration_ticks;
#endif
  frame->color_primaries = ctx->color_primaries;
  frame->color_trc = ctx->color_trc;
  frame->colorspace = ctx->colorspace;
  frame->color_range = ctx->color_range;

  const int sent = avcodec_send_frame(ctx, frame);
  if (sent == AVERROR(EAGAIN)) {
    return core::ErrorCode::not_ready;
  }
  if (sent < 0) {
    return core::ErrorCode::encode_failed;
  }
  return {};
}

core::Expected<hal::EncodedPacket> receive_encoded_packet(
    AVCodecContext* ctx, AVPacket* scratch_packet, hal::VideoCodec codec,
    const hal::ExportVideoTimeBase& time_base) {
  if (ctx == nullptr || scratch_packet == nullptr) {
    return core::ErrorCode::not_ready;
  }
  av_packet_unref(scratch_packet);
  const int received = avcodec_receive_packet(ctx, scratch_packet);
  if (received == AVERROR(EAGAIN)) {
    return core::ErrorCode::not_ready;
  }
  if (received == AVERROR_EOF) {
    return core::ErrorCode::container_eof;
  }
  if (received < 0) {
    return core::ErrorCode::encode_failed;
  }

  core::Expected<EncodedPacket> adopted = adopt_native_packet(scratch_packet);
  if (!adopted) {
    return adopted.error();
  }
  EncodedPacket out = std::move(adopted).value();
  const std::int64_t pts_ticks =
      (scratch_packet->pts != AV_NOPTS_VALUE) ? scratch_packet->pts : scratch_packet->dts;
  const std::int64_t dts_ticks =
      (scratch_packet->dts != AV_NOPTS_VALUE) ? scratch_packet->dts : pts_ticks;
  out.pts = std::chrono::nanoseconds{
      av_rescale_q(pts_ticks, ctx->time_base, kNanosecondsTimeBase)};
  out.dts = std::chrono::nanoseconds{
      av_rescale_q(dts_ticks, ctx->time_base, kNanosecondsTimeBase)};
  out.raw_pts = pts_ticks;
  out.raw_dts = dts_ticks;
  out.raw_duration =
      scratch_packet->duration > 0 ? scratch_packet->duration : time_base.ticks_per_frame;
  out.time_base_num = static_cast<std::uint32_t>(ctx->time_base.num);
  out.time_base_den = static_cast<std::uint32_t>(ctx->time_base.den);
  out.kind = StreamKind::video;
  out.stream_index = 0;
  out.is_key_frame = (scratch_packet->flags & AV_PKT_FLAG_KEY) != 0;
  const bool is_nalu = (codec == hal::VideoCodec::h264 || codec == hal::VideoCodec::hevc);
  out.bitstream_format = !is_nalu ? BitstreamFormat::raw_packet
                                  : (is_annexb_start(out.data) ? BitstreamFormat::annexb
                                                               : BitstreamFormat::avcc);
  return out;
}

hal::VideoStreamParams build_video_stream_params(const hal::VideoEncoderConfig& config,
                                                 const hal::ExportVideoTimeBase& time_base,
                                                 const hal::ColorInfo& effective_color,
                                                 const ParameterSetStore& parameter_sets,
                                                 const std::vector<std::uint8_t>& raw_extradata) {
  hal::VideoStreamParams params;
  params.codec = config.codec;
  params.profile = config.profile;
  params.width = config.width;
  params.height = config.height;
  params.frame_duration = std::chrono::nanoseconds{
      kNanosecondsPerSecond * static_cast<std::int64_t>(time_base.fps_den) /
      static_cast<std::int64_t>(time_base.fps_num)};
  params.fps_numerator = time_base.fps_num;
  params.fps_denominator = time_base.fps_den;
  params.time_base_num = 1U;
  params.time_base_den = time_base.timescale;
  params.parameter_sets = parameter_sets.sets();
  params.extradata = raw_extradata;
  params.color = effective_color;
  params.hdr_metadata = config.hdr_metadata;
  params.has_alpha = config.preserve_alpha || config.profile == hal::VideoProfile::prores_4444 ||
                     config.profile == hal::VideoProfile::prores_4444_xq;
  return params;
}

}  // namespace yacut::ffmpeg
