// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/hw_video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include "yacut/core/color_math.hpp"
#include "yacut/ffmpeg/encoded_packet.hpp"
#include "yacut/ffmpeg/parameter_sets.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::ffmpeg {
namespace {

constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr std::uint32_t kMaxHwWidth = 8192;
constexpr std::uint32_t kMaxHwHeight = 4320;
constexpr std::uint32_t kMaxHwSessions = 8;

inline std::uint8_t clamp_u8(int value) noexcept {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

using RgbToYuvCoeffs = core::color_math::RgbToYuvFixedQ8;

RgbToYuvCoeffs select_coeffs(const hal::ColorInfo& color) noexcept {
  return core::color_math::rgb_to_yuv_fixed_q8(color.matrix, color.range);
}

void convert_rgb32_to_nv12(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                           bool is_rgba, const hal::ColorInfo& color, AVFrame* dst) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  std::uint8_t* y_plane = dst->data[0];
  std::uint8_t* uv_plane = dst->data[1];
  const int y_stride = dst->linesize[0];
  const int uv_stride = dst->linesize[1];

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    std::uint8_t* y0 = y_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(y_stride);
    std::uint8_t* y1 = y0 + y_stride;
    std::uint8_t* uv_row =
        uv_plane + static_cast<std::size_t>(y / 2U) * static_cast<std::size_t>(uv_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset);
      y0[x + 1] = clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset);
      y1[x] = clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset);
      y1[x + 1] = clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uv_row[x] = clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128);
      uv_row[x + 1] = clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128);
    }
  }
}

void convert_rgb32_to_yuv420p(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                              bool is_rgba, const hal::ColorInfo& color, AVFrame* dst) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  std::uint8_t* y_plane = dst->data[0];
  std::uint8_t* u_plane = dst->data[1];
  std::uint8_t* v_plane = dst->data[2];
  const int y_stride = dst->linesize[0];
  const int u_stride = dst->linesize[1];
  const int v_stride = dst->linesize[2];

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    std::uint8_t* y0 = y_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(y_stride);
    std::uint8_t* y1 = y0 + y_stride;
    std::uint8_t* u_row =
        u_plane + static_cast<std::size_t>(y / 2U) * static_cast<std::size_t>(u_stride);
    std::uint8_t* v_row =
        v_plane + static_cast<std::size_t>(y / 2U) * static_cast<std::size_t>(v_stride);

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset);
      y0[x + 1] = clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset);
      y1[x] = clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset);
      y1[x + 1] = clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      u_row[x / 2U] = clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128);
      v_row[x / 2U] = clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128);
    }
  }
}

void convert_rgb32_to_p010(const std::uint8_t* src, std::uint32_t width, std::uint32_t height,
                           bool is_rgba, const hal::ColorInfo& color, AVFrame* dst) noexcept {
  const RgbToYuvCoeffs c = select_coeffs(color);
  const int r_idx = is_rgba ? 0 : 2;
  const int g_idx = 1;
  const int b_idx = is_rgba ? 2 : 0;
  const std::size_t src_stride = static_cast<std::size_t>(width) * 4U;

  std::uint8_t* y_plane = dst->data[0];
  std::uint8_t* uv_plane = dst->data[1];
  const int y_stride = dst->linesize[0];
  const int uv_stride = dst->linesize[1];

  for (std::uint32_t y = 0; y < height; y += 2) {
    const std::uint8_t* src0 = src + static_cast<std::size_t>(y) * src_stride;
    const std::uint8_t* src1 = src0 + src_stride;
    auto* y0 = reinterpret_cast<std::uint16_t*>(y_plane +
                                                static_cast<std::size_t>(y) *
                                                    static_cast<std::size_t>(y_stride));
    auto* y1 = reinterpret_cast<std::uint16_t*>(y_plane +
                                                static_cast<std::size_t>(y + 1U) *
                                                    static_cast<std::size_t>(y_stride));
    auto* uv_row = reinterpret_cast<std::uint16_t*>(uv_plane +
                                                    static_cast<std::size_t>(y / 2U) *
                                                        static_cast<std::size_t>(uv_stride));

    for (std::uint32_t x = 0; x < width; x += 2) {
      const std::uint8_t* p00 = src0 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p01 = p00 + 4U;
      const std::uint8_t* p10 = src1 + static_cast<std::size_t>(x) * 4U;
      const std::uint8_t* p11 = p10 + 4U;

      const int r00 = p00[r_idx], g00 = p00[g_idx], b00 = p00[b_idx];
      const int r01 = p01[r_idx], g01 = p01[g_idx], b01 = p01[b_idx];
      const int r10 = p10[r_idx], g10 = p10[g_idx], b10 = p10[b_idx];
      const int r11 = p11[r_idx], g11 = p11[g_idx], b11 = p11[b_idx];

      y0[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r00 + c.yg * g00 + c.yb * b00 + 128) >> 8) + c.y_offset) << 8);
      y0[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r01 + c.yg * g01 + c.yb * b01 + 128) >> 8) + c.y_offset) << 8);
      y1[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r10 + c.yg * g10 + c.yb * b10 + 128) >> 8) + c.y_offset) << 8);
      y1[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.yr * r11 + c.yg * g11 + c.yb * b11 + 128) >> 8) + c.y_offset) << 8);

      const int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
      const int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      const int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

      uv_row[x] = static_cast<std::uint16_t>(
          clamp_u8(((c.ur * r_avg + c.ug * g_avg + c.ub * b_avg + 128) >> 8) + 128) << 8);
      uv_row[x + 1] = static_cast<std::uint16_t>(
          clamp_u8(((c.vr * r_avg + c.vg * g_avg + c.vb * b_avg + 128) >> 8) + 128) << 8);
    }
  }
}

AVColorPrimaries to_av_primaries(hal::ColorPrimaries p) noexcept {
  switch (p) {
    case hal::ColorPrimaries::bt709:
      return AVCOL_PRI_BT709;
    case hal::ColorPrimaries::bt601:
      return AVCOL_PRI_SMPTE170M;
    case hal::ColorPrimaries::display_p3:
      return AVCOL_PRI_SMPTE432;
    case hal::ColorPrimaries::bt2020:
      return AVCOL_PRI_BT2020;
    case hal::ColorPrimaries::unspecified:
      return AVCOL_PRI_UNSPECIFIED;
  }
  return AVCOL_PRI_UNSPECIFIED;
}

AVColorTransferCharacteristic to_av_transfer(hal::TransferFunction t) noexcept {
  switch (t) {
    case hal::TransferFunction::sdr:
      return AVCOL_TRC_BT709;
    case hal::TransferFunction::srgb:
      return AVCOL_TRC_IEC61966_2_1;
    case hal::TransferFunction::linear:
      return AVCOL_TRC_LINEAR;
    case hal::TransferFunction::pq:
      return AVCOL_TRC_SMPTE2084;
    case hal::TransferFunction::hlg:
      return AVCOL_TRC_ARIB_STD_B67;
    case hal::TransferFunction::unspecified:
      return AVCOL_TRC_UNSPECIFIED;
  }
  return AVCOL_TRC_UNSPECIFIED;
}

AVColorSpace to_av_colorspace(hal::MatrixCoefficients m) noexcept {
  switch (m) {
    case hal::MatrixCoefficients::bt709:
      return AVCOL_SPC_BT709;
    case hal::MatrixCoefficients::bt601:
      return AVCOL_SPC_SMPTE170M;
    case hal::MatrixCoefficients::bt2020_ncl:
      return AVCOL_SPC_BT2020_NCL;
    case hal::MatrixCoefficients::smpte2085:
      return AVCOL_SPC_SMPTE2085;
    case hal::MatrixCoefficients::identity:
      return AVCOL_SPC_RGB;
    case hal::MatrixCoefficients::unspecified:
      return AVCOL_SPC_UNSPECIFIED;
  }
  return AVCOL_SPC_UNSPECIFIED;
}

AVColorRange to_av_range(hal::ColorRange r) noexcept {
  switch (r) {
    case hal::ColorRange::limited:
      return AVCOL_RANGE_MPEG;
    case hal::ColorRange::full:
      return AVCOL_RANGE_JPEG;
    case hal::ColorRange::unspecified:
      return AVCOL_RANGE_UNSPECIFIED;
  }
  return AVCOL_RANGE_UNSPECIFIED;
}

std::vector<const char*> candidate_names_for_platform(hal::VideoCodec codec) {
#if defined(_WIN32)
  switch (codec) {
    case hal::VideoCodec::h264:
      return {"h264_nvenc", "h264_qsv", "h264_amf", "h264_mf"};
    case hal::VideoCodec::hevc:
      return {"hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_mf"};
    case hal::VideoCodec::av1:
      return {"av1_nvenc", "av1_qsv", "av1_amf", "av1_mf"};
    case hal::VideoCodec::vp9:
      return {"vp9_qsv"};
    case hal::VideoCodec::prores:
      return {};
  }
#elif defined(__linux__)
  switch (codec) {
    case hal::VideoCodec::h264:
      return {"h264_nvenc", "h264_vaapi", "h264_v4l2m2m"};
    case hal::VideoCodec::hevc:
      return {"hevc_nvenc", "hevc_vaapi", "hevc_v4l2m2m"};
    case hal::VideoCodec::av1:
      return {"av1_nvenc", "av1_vaapi"};
    case hal::VideoCodec::vp9:
      return {"vp9_vaapi", "vp9_qsv"};
    case hal::VideoCodec::prores:
      return {};
  }
#elif defined(__APPLE__)
  switch (codec) {
    case hal::VideoCodec::h264:
      return {"h264_videotoolbox"};
    case hal::VideoCodec::hevc:
      return {"hevc_videotoolbox"};
    case hal::VideoCodec::prores:
      return {"prores_videotoolbox"};
    case hal::VideoCodec::av1:
    case hal::VideoCodec::vp9:
      return {};
  }
#else
  (void)codec;
#endif
  return {};
}

bool codec_supports_pix_fmt(const AVCodec* codec, AVPixelFormat target) noexcept {
  if (codec == nullptr) {
    return false;
  }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
  const void* raw_fmts = nullptr;
  int count = 0;
  if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &raw_fmts,
                                   &count) >= 0 &&
      raw_fmts != nullptr && count > 0) {
    const auto* fmts = static_cast<const AVPixelFormat*>(raw_fmts);
    for (int i = 0; i < count; ++i) {
      if (fmts[i] == target) {
        return true;
      }
    }
    return false;
  }
#else
  if (codec->pix_fmts != nullptr) {
    for (const AVPixelFormat* p = codec->pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
      if (*p == target) {
        return true;
      }
    }
    return false;
  }
#endif
  return true;
}

std::uint64_t estimate_auto_bitrate(const hal::VideoEncoderConfig& config) noexcept {
  double bpp = 0.16;
  switch (config.quality_preset) {
    case hal::VideoQualityPreset::low:
      bpp = 0.05;
      break;
    case hal::VideoQualityPreset::standard:
      bpp = 0.10;
      break;
    case hal::VideoQualityPreset::high:
      bpp = 0.18;
      break;
    case hal::VideoQualityPreset::ultra:
      bpp = 0.32;
      break;
  }
  if (config.codec == hal::VideoCodec::hevc) {
    bpp *= 0.65;
  } else if (config.codec == hal::VideoCodec::av1) {
    bpp *= 0.55;
  }
  const double fps =
      static_cast<double>(config.fps_numerator) / static_cast<double>(config.fps_denominator);
  const double pixels_per_sec =
      static_cast<double>(config.width) * static_cast<double>(config.height) * fps;
  return std::max<std::uint64_t>(200'000ULL, static_cast<std::uint64_t>(pixels_per_sec * bpp));
}

int quality_to_qp(const hal::VideoEncoderConfig& config) noexcept {
  if (config.rate_control == hal::VideoRateControlMode::constant_quality) {
    const float q = std::clamp(config.quality, 0.0F, 1.0F);
    return std::clamp(static_cast<int>(std::lround(40.0 - q * 24.0)), 14, 42);
  }
  switch (config.quality_preset) {
    case hal::VideoQualityPreset::low:
      return 30;
    case hal::VideoQualityPreset::standard:
      return 25;
    case hal::VideoQualityPreset::high:
      return 20;
    case hal::VideoQualityPreset::ultra:
      return 16;
  }
  return 20;
}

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

bool ends_with(std::string_view text, std::string_view suffix) noexcept {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

}  // namespace

std::vector<std::string> probe_hw_video_encoder_candidates(hal::VideoCodec codec) {
  std::vector<std::string> available;
  for (const char* name : candidate_names_for_platform(codec)) {
    if (avcodec_find_encoder_by_name(name) != nullptr) {
      available.emplace_back(name);
    }
  }
  return available;
}

class FFmpegHwVideoEncoder::Impl {
 public:
  ~Impl() { close(); }

  hal::VideoEncoderCapabilities query_capabilities() const noexcept {
    return hal::VideoEncoderCapabilities{
        .codec = hal::VideoCodec::h264,
        .max_width = kMaxHwWidth,
        .max_height = kMaxHwHeight,
        .max_session_count = kMaxHwSessions,
        .supports_hdr = true,
    };
  }

  core::Status configure(const hal::VideoEncoderConfig& config) {
    if (config.width < 2 || config.height < 2 || (config.width & 1U) != 0U ||
        (config.height & 1U) != 0U || config.fps_numerator == 0 || config.fps_denominator == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.width > kMaxHwWidth || config.height > kMaxHwHeight) {
      return core::ErrorCode::unsupported_format;
    }
    if (config.input_color.bit_depth == hal::BitDepth::bit12) {
      return core::ErrorCode::unsupported_format;
    }
    const bool is_10bit = (config.input_color.bit_depth == hal::BitDepth::bit10 ||
                           config.profile == hal::VideoProfile::hevc_main10);
    if (is_10bit && config.codec == hal::VideoCodec::h264) {
      return core::ErrorCode::unsupported_format;
    }

    close();

    hal::ColorInfo color = config.input_color;
    if (color.primaries == hal::ColorPrimaries::unspecified) {
      color.primaries = hal::ColorPrimaries::bt709;
    }
    if (color.transfer == hal::TransferFunction::unspecified) {
      color.transfer = hal::TransferFunction::sdr;
    }
    if (color.matrix == hal::MatrixCoefficients::identity ||
        color.matrix == hal::MatrixCoefficients::unspecified) {
      color.matrix = hal::MatrixCoefficients::bt709;
    }
    if (color.range == hal::ColorRange::unspecified) {
      color.range = hal::ColorRange::limited;
    }
    if (color.bit_depth == hal::BitDepth::unknown) {
      color.bit_depth = is_10bit ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
    }

    const hal::ExportVideoTimeBase tb =
        hal::compute_export_video_time_base(config.fps_numerator, config.fps_denominator);

    for (const char* name : candidate_names_for_platform(config.codec)) {
      const AVCodec* codec = avcodec_find_encoder_by_name(name);
      if (codec == nullptr) {
        continue;
      }
      if (try_open_candidate(codec, name, config, color, tb, is_10bit)) {
        config_ = config;
        effective_color_ = color;
        time_base_ = tb;
        is_10bit_ = is_10bit;
        backend_name_ = std::string("ffmpeg-") + name;
        flushed_ = false;
        configured_ = true;
        return {};
      }
      close();
    }

    return core::ErrorCode::unsupported_format;
  }

  core::Status submit_frame(const core::FrameRef& frame, std::chrono::nanoseconds pts) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    const std::int64_t pts_ticks =
        av_rescale_q_rnd(pts.count(), kNanosecondsTimeBase, context_->time_base, AV_ROUND_NEAR_INF);
    return submit_frame_internal(frame, pts_ticks);
  }

  core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                  std::uint32_t time_base_num, std::uint32_t time_base_den) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (time_base_num == 0 || time_base_den == 0) {
      return core::ErrorCode::invalid_argument;
    }
    const std::int64_t scaled =
        (time_base_num == 1U && time_base_den == time_base_.timescale)
            ? pts_ticks
            : av_rescale_q_rnd(pts_ticks,
                               AVRational{static_cast<int>(time_base_num),
                                          static_cast<int>(time_base_den)},
                               context_->time_base, AV_ROUND_NEAR_INF);
    return submit_frame_internal(frame, scaled);
  }

  core::Expected<hal::EncodedPacket> retrieve_packet_sync() {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    av_packet_unref(packet_);
    const int received = avcodec_receive_packet(context_, packet_);
    if (received == AVERROR(EAGAIN)) {
      return core::ErrorCode::not_ready;
    }
    if (received == AVERROR_EOF) {
      return core::ErrorCode::container_eof;
    }
    if (received < 0) {
      return core::ErrorCode::encode_failed;
    }

    core::Expected<EncodedPacket> adopted = adopt_native_packet(packet_);
    if (!adopted) {
      return adopted.error();
    }
    EncodedPacket out = std::move(adopted).value();
    const std::int64_t pts_ticks =
        (packet_->pts != AV_NOPTS_VALUE) ? packet_->pts : packet_->dts;
    const std::int64_t dts_ticks =
        (packet_->dts != AV_NOPTS_VALUE) ? packet_->dts : pts_ticks;
    out.pts = std::chrono::nanoseconds{
        av_rescale_q(pts_ticks, context_->time_base, kNanosecondsTimeBase)};
    out.dts = std::chrono::nanoseconds{
        av_rescale_q(dts_ticks, context_->time_base, kNanosecondsTimeBase)};
    out.raw_pts = pts_ticks;
    out.raw_dts = dts_ticks;
    out.raw_duration = packet_->duration > 0 ? packet_->duration : time_base_.ticks_per_frame;
    out.time_base_num = static_cast<std::uint32_t>(context_->time_base.num);
    out.time_base_den = static_cast<std::uint32_t>(context_->time_base.den);
    out.kind = StreamKind::video;
    out.stream_index = 0;
    out.is_key_frame = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
    const bool is_nalu =
        (config_.codec == hal::VideoCodec::h264 || config_.codec == hal::VideoCodec::hevc);
    out.bitstream_format = !is_nalu ? BitstreamFormat::raw_packet
                                    : (is_annexb_start(out.data) ? BitstreamFormat::annexb
                                                                 : BitstreamFormat::avcc);
    return out;
  }

  core::Status flush() {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    const int sent = avcodec_send_frame(context_, nullptr);
    if (sent < 0 && sent != AVERROR_EOF) {
      return core::ErrorCode::encode_failed;
    }
    flushed_ = true;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept {
    if (!configured_ || config_.fps_numerator == 0) {
      return std::chrono::nanoseconds::zero();
    }
    const std::int64_t frame_ns =
        kNanosecondsPerSecond * static_cast<std::int64_t>(config_.fps_denominator) /
        static_cast<std::int64_t>(config_.fps_numerator);
    const std::int64_t delay_frames =
        (context_ != nullptr && context_->max_b_frames > 0) ? (context_->max_b_frames + 2) : 2;
    return std::chrono::nanoseconds{frame_ns * delay_frames};
  }

  hal::VideoStreamParams stream_params() const {
    hal::VideoStreamParams params;
    if (!configured_) {
      return params;
    }
    params.codec = config_.codec;
    params.profile = config_.profile;
    params.width = config_.width;
    params.height = config_.height;
    params.frame_duration = std::chrono::nanoseconds{
        kNanosecondsPerSecond * static_cast<std::int64_t>(time_base_.fps_den) /
        static_cast<std::int64_t>(time_base_.fps_num)};
    params.fps_numerator = time_base_.fps_num;
    params.fps_denominator = time_base_.fps_den;
    params.time_base_num = 1U;
    params.time_base_den = time_base_.timescale;
    params.parameter_sets = parameter_sets_.sets();
    params.extradata = raw_extradata_;
    params.color = effective_color_;
    params.hdr_metadata = config_.hdr_metadata;
    return params;
  }

  std::string_view backend_name() const noexcept { return backend_name_; }

 private:
  bool try_open_candidate(const AVCodec* codec, std::string_view name,
                          const hal::VideoEncoderConfig& config, const hal::ColorInfo& color,
                          const hal::ExportVideoTimeBase& tb, bool is_10bit) {
    const bool is_vaapi = ends_with(name, "_vaapi");
    const bool is_nvenc = ends_with(name, "_nvenc");
    const bool is_qsv = ends_with(name, "_qsv");
    const bool is_amf = ends_with(name, "_amf");
    const bool is_mf = ends_with(name, "_mf");
    const bool is_v4l2 = ends_with(name, "_v4l2m2m");

    AVPixelFormat sw_fmt = AV_PIX_FMT_NONE;
    if (is_10bit) {
      if (is_vaapi || codec_supports_pix_fmt(codec, AV_PIX_FMT_P010LE)) {
        sw_fmt = AV_PIX_FMT_P010LE;
      } else {
        return false;
      }
    } else {
      if (is_vaapi || codec_supports_pix_fmt(codec, AV_PIX_FMT_NV12)) {
        sw_fmt = AV_PIX_FMT_NV12;
      } else if (codec_supports_pix_fmt(codec, AV_PIX_FMT_YUV420P)) {
        sw_fmt = AV_PIX_FMT_YUV420P;
      } else {
        return false;
      }
    }

    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      return false;
    }

    context_->width = static_cast<int>(config.width);
    context_->height = static_cast<int>(config.height);
    context_->time_base = AVRational{1, static_cast<int>(tb.timescale)};
    context_->framerate = AVRational{static_cast<int>(tb.fps_num), static_cast<int>(tb.fps_den)};
    context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (config.closed_gop) {
      context_->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    }
    context_->color_primaries = to_av_primaries(color.primaries);
    context_->color_trc = to_av_transfer(color.transfer);
    context_->colorspace = to_av_colorspace(color.matrix);
    context_->color_range = to_av_range(color.range);

    if (is_vaapi) {
      if (av_hwdevice_ctx_create(&hw_device_ctx_, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) <
              0 ||
          hw_device_ctx_ == nullptr) {
        return false;
      }
      hw_frames_ctx_ = av_hwframe_ctx_alloc(hw_device_ctx_);
      if (hw_frames_ctx_ == nullptr) {
        return false;
      }
      auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(hw_frames_ctx_->data);
      frames_ctx->format = AV_PIX_FMT_VAAPI;
      frames_ctx->sw_format = sw_fmt;
      frames_ctx->width = static_cast<int>(config.width);
      frames_ctx->height = static_cast<int>(config.height);
      frames_ctx->initial_pool_size = 8;
      if (av_hwframe_ctx_init(hw_frames_ctx_) < 0) {
        return false;
      }
      context_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
      context_->pix_fmt = AV_PIX_FMT_VAAPI;
      use_vaapi_upload_ = true;
    } else {
      context_->pix_fmt = sw_fmt;
      use_vaapi_upload_ = false;
    }

    const bool all_intra = (config.keyframe_interval.count() == 0);
    if (all_intra) {
      context_->gop_size = 1;
      context_->max_b_frames = 0;
    } else {
      const double fps = static_cast<double>(config.fps_numerator) /
                         static_cast<double>(config.fps_denominator);
      const long long gop = std::llround(
          static_cast<double>(config.keyframe_interval.count()) * fps / 1000.0);
      context_->gop_size = static_cast<int>(std::max<long long>(1, gop));
      if (is_v4l2 || config.profile == hal::VideoProfile::h264_baseline) {
        context_->max_b_frames = 0;
      } else if (config.max_b_frames >= 0) {
        context_->max_b_frames = config.max_b_frames;
      } else {
        context_->max_b_frames = 2;
      }
    }

    // 按各厂商硬件编码器映射速度档位与码控参数。
    const hal::VideoRateControlMode mode =
        (config.rate_control == hal::VideoRateControlMode::preset_auto && config.bitrate > 0)
            ? hal::VideoRateControlMode::vbr
            : config.rate_control;
    const int qp = quality_to_qp(config);
    const std::uint64_t target_br =
        config.bitrate > 0 ? config.bitrate : estimate_auto_bitrate(config);
    const std::uint64_t max_br =
        config.max_bitrate > 0 ? std::max(config.max_bitrate, target_br) : (target_br * 3U / 2U);

    if (is_nvenc) {
      const char* preset = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "p1"
                           : config.speed_preset == hal::EncoderSpeedPreset::quality ? "p6"
                                                                                     : "p4";
      av_opt_set(context_->priv_data, "preset", preset, 0);
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set(context_->priv_data, "rc", "vbr", 0);
        av_opt_set_int(context_->priv_data, "cq", qp, 0);
        context_->bit_rate = 0;
      } else if (mode == hal::VideoRateControlMode::cbr) {
        av_opt_set(context_->priv_data, "rc", "cbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(target_br);
        context_->rc_buffer_size = static_cast<int>(
            std::min<std::uint64_t>(target_br, static_cast<std::uint64_t>(INT32_MAX)));
      } else {
        av_opt_set(context_->priv_data, "rc", "vbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(max_br);
      }
    } else if (is_qsv) {
      const char* preset = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "veryfast"
                           : config.speed_preset == hal::EncoderSpeedPreset::quality ? "slow"
                                                                                     : "medium";
      av_opt_set(context_->priv_data, "preset", preset, 0);
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set_int(context_->priv_data, "global_quality", qp, 0);
      } else {
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(
            mode == hal::VideoRateControlMode::cbr ? target_br : max_br);
      }
    } else if (is_amf) {
      const char* quality = config.speed_preset == hal::EncoderSpeedPreset::fast     ? "speed"
                            : config.speed_preset == hal::EncoderSpeedPreset::quality ? "quality"
                                                                                      : "balanced";
      av_opt_set(context_->priv_data, "quality", quality, 0);
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set(context_->priv_data, "rc", "cqp", 0);
        av_opt_set_int(context_->priv_data, "qp_i", qp, 0);
        av_opt_set_int(context_->priv_data, "qp_p", qp, 0);
      } else if (mode == hal::VideoRateControlMode::cbr) {
        av_opt_set(context_->priv_data, "rc", "cbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
      } else {
        av_opt_set(context_->priv_data, "rc", "vbr_peak", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(max_br);
      }
    } else if (is_mf) {
      if (mode == hal::VideoRateControlMode::cbr) {
        av_opt_set(context_->priv_data, "rate_control", "cbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
      } else if (mode == hal::VideoRateControlMode::vbr) {
        av_opt_set(context_->priv_data, "rate_control", "u_vbr", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
      } else {
        const int mf_q = std::clamp(100 - qp * 2, 20, 95);
        av_opt_set(context_->priv_data, "rate_control", "quality", 0);
        av_opt_set_int(context_->priv_data, "quality", mf_q, 0);
      }
    } else if (is_vaapi) {
      if (mode == hal::VideoRateControlMode::preset_auto ||
          mode == hal::VideoRateControlMode::constant_quality) {
        av_opt_set(context_->priv_data, "rc_mode", "CQP", 0);
        av_opt_set_int(context_->priv_data, "qp", qp, 0);
      } else {
        av_opt_set(context_->priv_data, "rc_mode",
                   mode == hal::VideoRateControlMode::cbr ? "CBR" : "VBR", 0);
        context_->bit_rate = static_cast<std::int64_t>(target_br);
        context_->rc_max_rate = static_cast<std::int64_t>(
            mode == hal::VideoRateControlMode::cbr ? target_br : max_br);
      }
    } else {
      // V4L2 M2M / VideoToolbox 等统一走 bit_rate。
      context_->bit_rate = static_cast<std::int64_t>(target_br);
    }

    if (avcodec_open2(context_, codec, nullptr) < 0) {
      return false;
    }

    sw_frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (sw_frame_ == nullptr || packet_ == nullptr) {
      return false;
    }
    sw_frame_->format = sw_fmt;
    sw_frame_->width = static_cast<int>(config.width);
    sw_frame_->height = static_cast<int>(config.height);
    if (av_frame_get_buffer(sw_frame_, 32) < 0) {
      return false;
    }
    if (use_vaapi_upload_) {
      hw_frame_ = av_frame_alloc();
      if (hw_frame_ == nullptr) {
        return false;
      }
    }
    sw_pix_fmt_ = sw_fmt;

    parameter_sets_.clear();
    raw_extradata_.clear();
    const bool is_nalu =
        (config.codec == hal::VideoCodec::h264 || config.codec == hal::VideoCodec::hevc);
    if (context_->extradata != nullptr && context_->extradata_size > 0) {
      if (!is_nalu) {
        raw_extradata_.assign(context_->extradata,
                              context_->extradata + context_->extradata_size);
      } else {
        const VideoCodec ps_codec =
            config.codec == hal::VideoCodec::hevc ? VideoCodec::hevc : VideoCodec::h264;
        const std::span<const std::uint8_t> extradata(
            context_->extradata, static_cast<std::size_t>(context_->extradata_size));
        if (!parameter_sets_.parse_extradata(extradata, ps_codec).ok()) {
          return false;
        }
      }
    }
    return true;
  }

  core::Status submit_frame_internal(const core::FrameRef& frame, std::int64_t pts_ticks) {
    if (!configured_ || context_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return core::ErrorCode::invalid_argument;
    }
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
    if (texture->width != config_.width || texture->height != config_.height) {
      return core::ErrorCode::invalid_argument;
    }

    if (av_frame_make_writable(sw_frame_) < 0) {
      return core::ErrorCode::encode_failed;
    }

    const auto* src_bytes = static_cast<const std::uint8_t*>(texture->native_texture);
    const std::uint32_t w = config_.width;
    const std::uint32_t h = config_.height;
    const std::uint32_t cw = (w + 1U) / 2U;
    const std::uint32_t ch = (h + 1U) / 2U;

    if (sw_pix_fmt_ == AV_PIX_FMT_NV12) {
      if (texture->format == hal::PixelFormat::nv12) {
        for (std::uint32_t y = 0; y < h; ++y) {
          std::memcpy(sw_frame_->data[0] + static_cast<std::size_t>(y) * sw_frame_->linesize[0],
                      src_bytes + static_cast<std::size_t>(y) * w, w);
        }
        const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 2U;
        const std::uint8_t* uv_src = src_bytes + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          std::memcpy(sw_frame_->data[1] + static_cast<std::size_t>(cy) * sw_frame_->linesize[1],
                      uv_src + static_cast<std::size_t>(cy) * uv_row_bytes, uv_row_bytes);
        }
      } else if (texture->format == hal::PixelFormat::p010) {
        const auto* y16 = reinterpret_cast<const std::uint16_t*>(src_bytes);
        for (std::uint32_t y = 0; y < h; ++y) {
          std::uint8_t* row =
              sw_frame_->data[0] + static_cast<std::size_t>(y) * sw_frame_->linesize[0];
          const std::uint16_t* srow = y16 + static_cast<std::size_t>(y) * w;
          for (std::uint32_t x = 0; x < w; ++x) {
            row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
          }
        }
        const std::size_t uv_elems = static_cast<std::size_t>(cw) * 2U;
        const auto* uv16 = y16 + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          std::uint8_t* row =
              sw_frame_->data[1] + static_cast<std::size_t>(cy) * sw_frame_->linesize[1];
          const std::uint16_t* srow = uv16 + static_cast<std::size_t>(cy) * uv_elems;
          for (std::size_t x = 0; x < uv_elems; ++x) {
            row[x] = static_cast<std::uint8_t>(srow[x] >> 8U);
          }
        }
      } else {
        convert_rgb32_to_nv12(src_bytes, w, h, texture->format == hal::PixelFormat::rgba8,
                              effective_color_, sw_frame_);
      }
    } else if (sw_pix_fmt_ == AV_PIX_FMT_YUV420P) {
      if (texture->format == hal::PixelFormat::nv12) {
        for (std::uint32_t y = 0; y < h; ++y) {
          std::memcpy(sw_frame_->data[0] + static_cast<std::size_t>(y) * sw_frame_->linesize[0],
                      src_bytes + static_cast<std::size_t>(y) * w, w);
        }
        const std::uint8_t* uv_src = src_bytes + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          const std::uint8_t* uv_row = uv_src + static_cast<std::size_t>(cy) * cw * 2U;
          std::uint8_t* u_dst =
              sw_frame_->data[1] + static_cast<std::size_t>(cy) * sw_frame_->linesize[1];
          std::uint8_t* v_dst =
              sw_frame_->data[2] + static_cast<std::size_t>(cy) * sw_frame_->linesize[2];
          for (std::uint32_t cx = 0; cx < cw; ++cx) {
            u_dst[cx] = uv_row[cx * 2U + 0];
            v_dst[cx] = uv_row[cx * 2U + 1];
          }
        }
      } else if (texture->format == hal::PixelFormat::p010) {
        return core::ErrorCode::unsupported_format;
      } else {
        convert_rgb32_to_yuv420p(src_bytes, w, h, texture->format == hal::PixelFormat::rgba8,
                                 effective_color_, sw_frame_);
      }
    } else if (sw_pix_fmt_ == AV_PIX_FMT_P010LE) {
      if (texture->format == hal::PixelFormat::p010) {
        const std::size_t y_row_bytes = static_cast<std::size_t>(w) * 2U;
        for (std::uint32_t y = 0; y < h; ++y) {
          std::memcpy(sw_frame_->data[0] + static_cast<std::size_t>(y) * sw_frame_->linesize[0],
                      src_bytes + static_cast<std::size_t>(y) * y_row_bytes, y_row_bytes);
        }
        const std::size_t uv_row_bytes = static_cast<std::size_t>(cw) * 4U;
        const std::uint8_t* uv_src = src_bytes + y_row_bytes * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          std::memcpy(sw_frame_->data[1] + static_cast<std::size_t>(cy) * sw_frame_->linesize[1],
                      uv_src + static_cast<std::size_t>(cy) * uv_row_bytes, uv_row_bytes);
        }
      } else if (texture->format == hal::PixelFormat::nv12) {
        for (std::uint32_t y = 0; y < h; ++y) {
          auto* row = reinterpret_cast<std::uint16_t*>(
              sw_frame_->data[0] + static_cast<std::size_t>(y) * sw_frame_->linesize[0]);
          const std::uint8_t* srow = src_bytes + static_cast<std::size_t>(y) * w;
          for (std::uint32_t x = 0; x < w; ++x) {
            row[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
          }
        }
        const std::size_t uv_elems = static_cast<std::size_t>(cw) * 2U;
        const std::uint8_t* uv_src = src_bytes + static_cast<std::size_t>(w) * h;
        for (std::uint32_t cy = 0; cy < ch; ++cy) {
          auto* row = reinterpret_cast<std::uint16_t*>(
              sw_frame_->data[1] + static_cast<std::size_t>(cy) * sw_frame_->linesize[1]);
          const std::uint8_t* srow = uv_src + static_cast<std::size_t>(cy) * uv_elems;
          for (std::size_t x = 0; x < uv_elems; ++x) {
            row[x] = static_cast<std::uint16_t>(srow[x]) << 8U;
          }
        }
      } else {
        convert_rgb32_to_p010(src_bytes, w, h, texture->format == hal::PixelFormat::rgba8,
                              effective_color_, sw_frame_);
      }
    }

    AVFrame* frame_to_send = sw_frame_;
    if (use_vaapi_upload_) {
      av_frame_unref(hw_frame_);
      if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
        return core::ErrorCode::encode_failed;
      }
      if (av_hwframe_transfer_data(hw_frame_, sw_frame_, 0) < 0) {
        return core::ErrorCode::encode_failed;
      }
      frame_to_send = hw_frame_;
    }

    frame_to_send->pts = pts_ticks;
#if LIBAVUTIL_VERSION_MAJOR >= 58
    frame_to_send->duration = time_base_.ticks_per_frame;
#endif
    frame_to_send->color_primaries = context_->color_primaries;
    frame_to_send->color_trc = context_->color_trc;
    frame_to_send->colorspace = context_->colorspace;
    frame_to_send->color_range = context_->color_range;

    const int sent = avcodec_send_frame(context_, frame_to_send);
    if (sent == AVERROR(EAGAIN)) {
      return core::ErrorCode::not_ready;
    }
    if (sent < 0) {
      return core::ErrorCode::encode_failed;
    }
    return {};
  }

  void close() noexcept {
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (hw_frame_ != nullptr) {
      av_frame_free(&hw_frame_);
    }
    if (sw_frame_ != nullptr) {
      av_frame_free(&sw_frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    if (hw_frames_ctx_ != nullptr) {
      av_buffer_unref(&hw_frames_ctx_);
    }
    if (hw_device_ctx_ != nullptr) {
      av_buffer_unref(&hw_device_ctx_);
    }
    parameter_sets_.clear();
    raw_extradata_.clear();
    backend_name_.clear();
    sw_pix_fmt_ = AV_PIX_FMT_NONE;
    use_vaapi_upload_ = false;
    is_10bit_ = false;
    flushed_ = false;
    configured_ = false;
  }

  AVCodecContext* context_ = nullptr;
  AVBufferRef* hw_device_ctx_ = nullptr;
  AVBufferRef* hw_frames_ctx_ = nullptr;
  AVFrame* sw_frame_ = nullptr;
  AVFrame* hw_frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVPixelFormat sw_pix_fmt_ = AV_PIX_FMT_NONE;
  ParameterSetStore parameter_sets_;
  std::vector<std::uint8_t> raw_extradata_;
  hal::VideoEncoderConfig config_;
  hal::ExportVideoTimeBase time_base_{};
  hal::ColorInfo effective_color_;
  std::string backend_name_;
  bool use_vaapi_upload_ = false;
  bool is_10bit_ = false;
  bool flushed_ = false;
  bool configured_ = false;
};

FFmpegHwVideoEncoder::FFmpegHwVideoEncoder() : impl_(std::make_unique<Impl>()) {}

FFmpegHwVideoEncoder::~FFmpegHwVideoEncoder() = default;

hal::VideoEncoderCapabilities FFmpegHwVideoEncoder::query_capabilities() const noexcept {
  return impl_->query_capabilities();
}

core::Status FFmpegHwVideoEncoder::configure(const hal::VideoEncoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegHwVideoEncoder::submit_frame(const core::FrameRef& frame,
                                                std::chrono::nanoseconds pts) {
  return impl_->submit_frame(frame, pts);
}

core::Status FFmpegHwVideoEncoder::submit_frame_ticks(const core::FrameRef& frame,
                                                      std::int64_t pts_ticks,
                                                      std::uint32_t time_base_num,
                                                      std::uint32_t time_base_den) {
  return impl_->submit_frame_ticks(frame, pts_ticks, time_base_num, time_base_den);
}

core::Task<core::Expected<hal::EncodedPacket>> FFmpegHwVideoEncoder::retrieve_packet() {
  co_return impl_->retrieve_packet_sync();
}

core::Status FFmpegHwVideoEncoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegHwVideoEncoder::latency() const noexcept {
  return impl_->latency();
}

hal::VideoStreamParams FFmpegHwVideoEncoder::stream_params() const {
  return impl_->stream_params();
}

std::string_view FFmpegHwVideoEncoder::backend_name() const noexcept {
  return impl_->backend_name();
}

}  // namespace yacut::ffmpeg
