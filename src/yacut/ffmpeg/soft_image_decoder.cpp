// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/ffmpeg/soft_image_decoder.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/icc_profile.hpp"
#include "yacut/ffmpeg/color_mapping.hpp"
#include "yacut/ffmpeg/display_orientation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

namespace yacut::ffmpeg {

namespace {

using core::ErrorCode;

struct FormatGuard {
  AVFormatContext* ctx = nullptr;
  ~FormatGuard() {
    if (ctx != nullptr) {
      avformat_close_input(&ctx);
    }
  }
};

struct CodecGuard {
  AVCodecContext* ctx = nullptr;
  ~CodecGuard() {
    if (ctx != nullptr) {
      avcodec_free_context(&ctx);
    }
  }
};

struct PacketGuard {
  AVPacket* pkt = nullptr;
  ~PacketGuard() {
    if (pkt != nullptr) {
      av_packet_free(&pkt);
    }
  }
};

struct FrameGuard {
  AVFrame* frame = nullptr;
  ~FrameGuard() {
    if (frame != nullptr) {
      av_frame_free(&frame);
    }
  }
};

std::uint8_t clamp_u8(int value) noexcept {
  if (value < 0) return 0;
  if (value > 255) return 255;
  return static_cast<std::uint8_t>(value);
}

std::uint8_t float01_to_u8(float value) noexcept {
  const float c = std::clamp(value, 0.0F, 1.0F);
  return static_cast<std::uint8_t>(std::clamp(std::lround(c * 255.0F), 0L, 255L));
}

// 为 HEIC / HEIF / AVIF 等多流 ISOBMFF 容器挑选主图像流：
// 跳过缩略图（attached_pic / timed_thumbnails）与辅助通道（dependent / 单通道 Alpha/Depth），
// 在同级候选中优先 AV_DISPOSITION_DEFAULT，其次按像素面积最大者。
int select_primary_image_stream(const AVFormatContext* ctx) noexcept {
  if (ctx == nullptr) {
    return -1;
  }
  int best_index = -1;
  using RankKey = std::tuple<bool, bool, bool, bool, std::uint64_t>;
  RankKey best_key{false, false, false, false, 0ULL};

  for (unsigned i = 0; i < ctx->nb_streams; ++i) {
    const AVStream* st = ctx->streams[i];
    if (st == nullptr || st->codecpar == nullptr ||
        st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
      continue;
    }
    const bool is_thumbnail =
        (st->disposition & (AV_DISPOSITION_ATTACHED_PIC | AV_DISPOSITION_TIMED_THUMBNAILS)) != 0;
    const bool is_dependent = (st->disposition & AV_DISPOSITION_DEPENDENT) != 0;
    const AVPixFmtDescriptor* desc =
        av_pix_fmt_desc_get(static_cast<AVPixelFormat>(st->codecpar->format));
    const bool is_monochrome = (desc != nullptr && desc->nb_components == 1);
    const bool is_default = (st->disposition & AV_DISPOSITION_DEFAULT) != 0;
    const auto w = static_cast<std::uint64_t>(std::max(st->codecpar->width, 0));
    const auto h = static_cast<std::uint64_t>(std::max(st->codecpar->height, 0));
    const std::uint64_t area = w * h;

    const RankKey key{!is_thumbnail, !is_dependent, !is_monochrome, is_default, area};
    if (best_index < 0 || key > best_key) {
      best_index = static_cast<int>(i);
      best_key = key;
    }
  }
  return best_index;
}

std::optional<core::icc::IccRgbProfile> extract_icc_profile(const AVFrame* frame,
                                                            const AVStream* stream) noexcept {
  if (frame != nullptr) {
    const AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_ICC_PROFILE);
    if (sd != nullptr && sd->data != nullptr && sd->size > 0) {
      auto parsed = core::icc::parse_rgb_icc_profile(
          std::span<const std::uint8_t>(sd->data, static_cast<std::size_t>(sd->size)));
      if (parsed.has_value()) {
        return parsed;
      }
    }
  }
  if (stream != nullptr && stream->codecpar != nullptr &&
      stream->codecpar->coded_side_data != nullptr && stream->codecpar->nb_coded_side_data > 0) {
    for (int i = 0; i < stream->codecpar->nb_coded_side_data; ++i) {
      const AVPacketSideData& sd = stream->codecpar->coded_side_data[i];
      if (sd.type == AV_PKT_DATA_ICC_PROFILE && sd.data != nullptr && sd.size > 0) {
        auto parsed = core::icc::parse_rgb_icc_profile(
            std::span<const std::uint8_t>(sd.data, static_cast<std::size_t>(sd.size)));
        if (parsed.has_value()) {
          return parsed;
        }
      }
    }
  }
  return std::nullopt;
}

hal::ColorInfo resolve_frame_color(const AVFrame* frame, const AVStream* stream) noexcept {
  const auto frame_fmt = static_cast<AVPixelFormat>(frame->format);
  const hal::ColorInfo frame_ci = extract_av_color_info(
      frame->color_primaries, frame->color_trc, frame->colorspace, frame->color_range, frame_fmt);
  if (stream == nullptr || stream->codecpar == nullptr) {
    return frame_ci;
  }
  const AVCodecParameters* par = stream->codecpar;
  const hal::ColorInfo stream_ci =
      extract_av_color_info(par->color_primaries, par->color_trc, par->color_space,
                            par->color_range, static_cast<AVPixelFormat>(par->format));
  return merge_unspecified_color(frame_ci, stream_ci);
}

std::optional<hal::HdrStaticMetadata> extract_frame_hdr_metadata(const AVFrame* frame,
                                                                 const AVStream* stream) noexcept {
  hal::HdrStaticMetadata hdr{};
  bool has_hdr = false;
  if (frame != nullptr) {
    if (const AVFrameSideData* cll_sd =
            av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
        cll_sd != nullptr && cll_sd->data != nullptr &&
        static_cast<std::size_t>(cll_sd->size) >= sizeof(AVContentLightMetadata)) {
      AVContentLightMetadata cll{};
      std::memcpy(&cll, cll_sd->data, sizeof(cll));
      if (cll.MaxCLL > 0) {
        hdr.max_content_light_level = static_cast<float>(cll.MaxCLL);
        has_hdr = true;
      }
      if (cll.MaxFALL > 0) {
        hdr.max_frame_average_light_level = static_cast<float>(cll.MaxFALL);
        has_hdr = true;
      }
    }
    if (const AVFrameSideData* mdm_sd =
            av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
        mdm_sd != nullptr && mdm_sd->data != nullptr &&
        static_cast<std::size_t>(mdm_sd->size) >= sizeof(AVMasteringDisplayMetadata)) {
      AVMasteringDisplayMetadata mdm{};
      std::memcpy(&mdm, mdm_sd->data, sizeof(mdm));
      if (mdm.has_luminance != 0) {
        if (mdm.max_luminance.den > 0) {
          hdr.mastering_max_luminance = static_cast<float>(av_q2d(mdm.max_luminance));
          has_hdr = true;
        }
        if (mdm.min_luminance.den > 0) {
          hdr.mastering_min_luminance = static_cast<float>(av_q2d(mdm.min_luminance));
          has_hdr = true;
        }
      }
    }
  }
  if (has_hdr && hdr.valid()) {
    return hdr;
  }
  if (stream != nullptr && stream->codecpar != nullptr) {
    return extract_coded_side_data(stream->codecpar->coded_side_data,
                                   stream->codecpar->nb_coded_side_data)
        .hdr_metadata;
  }
  return std::nullopt;
}

hal::MatrixCoefficients resolve_yuv_matrix(const hal::ColorInfo& color, bool is_10bit) noexcept {
  if (color.matrix == hal::MatrixCoefficients::bt709 ||
      color.matrix == hal::MatrixCoefficients::bt601 ||
      color.matrix == hal::MatrixCoefficients::bt2020_ncl) {
    return color.matrix;
  }
  if (color.primaries == hal::ColorPrimaries::bt2020) {
    return hal::MatrixCoefficients::bt2020_ncl;
  }
  return is_10bit ? hal::MatrixCoefficients::bt709 : hal::MatrixCoefficients::bt601;
}

struct InlineColorPipeline {
  bool is_hdr = false;
  bool apply_gamut = false;
  std::uint32_t src_tf_code = core::color_math::kTransferSrgb;
  float peak_nits = 1000.0F;
  core::color_math::Mat3 gamut_mat{};

  static InlineColorPipeline make(const hal::ColorInfo& color,
                                  const std::optional<hal::HdrStaticMetadata>& hdr_meta,
                                  bool has_icc) noexcept {
    InlineColorPipeline pipe;
    pipe.is_hdr = color.hdr();
    const bool wide_gamut = (color.primaries == hal::ColorPrimaries::display_p3 ||
                             color.primaries == hal::ColorPrimaries::bt2020);
    if (pipe.is_hdr) {
      pipe.src_tf_code = core::color_math::transfer_code(color.transfer);
      pipe.peak_nits = core::color_math::effective_hdr_peak_nits(color.transfer, hdr_meta);
      pipe.apply_gamut = wide_gamut;
      if (pipe.apply_gamut) {
        pipe.gamut_mat =
            core::color_math::gamut_matrix(color.primaries, hal::ColorPrimaries::bt709);
      }
    } else if (!has_icc && wide_gamut) {
      pipe.apply_gamut = true;
      pipe.src_tf_code = (color.transfer == hal::TransferFunction::linear)
                             ? core::color_math::kTransferLinear
                             : ((color.transfer == hal::TransferFunction::sdr)
                                    ? core::color_math::kTransferBt709
                                    : core::color_math::kTransferSrgb);
      pipe.gamut_mat = core::color_math::gamut_matrix(color.primaries, hal::ColorPrimaries::bt709);
    }
    return pipe;
  }

  bool active() const noexcept { return is_hdr || apply_gamut; }

  void write_bgra8(float r, float g, float b, std::uint8_t a, std::uint8_t* dst) const noexcept {
    if (!active()) {
      dst[0] = float01_to_u8(b);
      dst[1] = float01_to_u8(g);
      dst[2] = float01_to_u8(r);
      dst[3] = a;
      return;
    }
    std::array<float, 3> lin{};
    if (is_hdr) {
      lin = core::color_math::hdr_to_sdr_linear_rgb(r, g, b, src_tf_code, peak_nits);
    } else {
      lin = {core::color_math::to_linear(r, src_tf_code),
             core::color_math::to_linear(g, src_tf_code),
             core::color_math::to_linear(b, src_tf_code)};
    }
    if (apply_gamut) {
      const float mr = gamut_mat.m[0][0] * lin[0] + gamut_mat.m[0][1] * lin[1] +
                       gamut_mat.m[0][2] * lin[2];
      const float mg = gamut_mat.m[1][0] * lin[0] + gamut_mat.m[1][1] * lin[1] +
                       gamut_mat.m[1][2] * lin[2];
      const float mb = gamut_mat.m[2][0] * lin[0] + gamut_mat.m[2][1] * lin[1] +
                       gamut_mat.m[2][2] * lin[2];
      lin = core::color_math::gamut_clip_preserve_luma_bt709(mr, mg, mb);
    }
    dst[0] = core::color_math::linear_to_u8_fast(lin[2], core::color_math::kTransferSrgb);
    dst[1] = core::color_math::linear_to_u8_fast(lin[1], core::color_math::kTransferSrgb);
    dst[2] = core::color_math::linear_to_u8_fast(lin[0], core::color_math::kTransferSrgb);
    dst[3] = a;
  }
};

void apply_cicp_pipeline_to_bgra8(std::vector<std::uint8_t>& bgra,
                                  const InlineColorPipeline& pipe) noexcept {
  if (!pipe.active()) {
    return;
  }
  const std::size_t pixel_count = bgra.size() / 4U;
  for (std::size_t i = 0; i < pixel_count; ++i) {
    std::uint8_t* px = bgra.data() + i * 4U;
    const float b = static_cast<float>(px[0]) / 255.0F;
    const float g = static_cast<float>(px[1]) / 255.0F;
    const float r = static_cast<float>(px[2]) / 255.0F;
    pipe.write_bgra8(r, g, b, px[3], px);
  }
}

bool convert_yuv8_to_bgra(const AVFrame* frame, const hal::ColorInfo& color,
                          const InlineColorPipeline& pipe, std::vector<std::uint8_t>& bgra,
                          bool& color_handled) {
  const int w = frame->width;
  const int h = frame->height;
  const AVPixelFormat fmt = static_cast<AVPixelFormat>(frame->format);

  int shift_x = 0;
  int shift_y = 0;
  bool has_alpha = false;
  bool full_range = (color.range == hal::ColorRange::full);
  switch (fmt) {
    case AV_PIX_FMT_YUVJ420P:
      full_range = true;
      [[fallthrough]];
    case AV_PIX_FMT_YUV420P:
      shift_x = 1;
      shift_y = 1;
      break;
    case AV_PIX_FMT_YUVA420P:
      shift_x = 1;
      shift_y = 1;
      has_alpha = true;
      break;
    case AV_PIX_FMT_YUVJ422P:
      full_range = true;
      [[fallthrough]];
    case AV_PIX_FMT_YUV422P:
      shift_x = 1;
      shift_y = 0;
      break;
    case AV_PIX_FMT_YUVA422P:
      shift_x = 1;
      shift_y = 0;
      has_alpha = true;
      break;
    case AV_PIX_FMT_YUVJ444P:
      full_range = true;
      [[fallthrough]];
    case AV_PIX_FMT_YUV444P:
      shift_x = 0;
      shift_y = 0;
      break;
    case AV_PIX_FMT_YUVA444P:
      shift_x = 0;
      shift_y = 0;
      has_alpha = true;
      break;
    default:
      return false;
  }

  if (frame->data[0] == nullptr || frame->data[1] == nullptr || frame->data[2] == nullptr) {
    return false;
  }

  const hal::MatrixCoefficients matrix = resolve_yuv_matrix(color, /*is_10bit=*/false);
  const hal::ColorRange range = full_range ? hal::ColorRange::full : hal::ColorRange::limited;
  const core::color_math::YuvToRgbCoeffs coeffs =
      core::color_math::yuv_to_rgb_coeffs(matrix, range, /*is_10bit=*/false);

  bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);

  for (int y = 0; y < h; ++y) {
    const std::uint8_t* y_row = frame->data[0] + y * frame->linesize[0];
    const std::uint8_t* u_row = frame->data[1] + (y >> shift_y) * frame->linesize[1];
    const std::uint8_t* v_row = frame->data[2] + (y >> shift_y) * frame->linesize[2];
    const std::uint8_t* a_row =
        has_alpha && frame->data[3] != nullptr ? (frame->data[3] + y * frame->linesize[3]) : nullptr;
    std::uint8_t* dst = bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;

    for (int x = 0; x < w; ++x) {
      const int cx = x >> shift_x;
      const float yn = static_cast<float>(y_row[x]) / 255.0F;
      const float un = static_cast<float>(u_row[cx]) / 255.0F;
      const float vn = static_cast<float>(v_row[cx]) / 255.0F;

      const float yv = (yn - coeffs.y_offset) * coeffs.y_scale;
      const float uv = (un - coeffs.chroma_zero) * coeffs.chroma_scale;
      const float vv = (vn - coeffs.chroma_zero) * coeffs.chroma_scale;

      const float r = std::clamp(yv + coeffs.r_v * vv, 0.0F, 1.0F);
      const float g = std::clamp(yv + coeffs.g_u * uv + coeffs.g_v * vv, 0.0F, 1.0F);
      const float b = std::clamp(yv + coeffs.b_u * uv, 0.0F, 1.0F);
      const std::uint8_t a = a_row != nullptr ? a_row[x] : 255U;

      pipe.write_bgra8(r, g, b, a, dst + static_cast<std::size_t>(x) * 4U);
    }
  }
  color_handled = pipe.active();
  return true;
}

bool convert_yuv10_to_bgra(const AVFrame* frame, const hal::ColorInfo& color,
                           const InlineColorPipeline& pipe, std::vector<std::uint8_t>& bgra,
                           bool& color_handled) {
  const int w = frame->width;
  const int h = frame->height;
  const AVPixelFormat fmt = static_cast<AVPixelFormat>(frame->format);

  int shift_x = 0;
  int shift_y = 0;
  bool has_alpha = false;
  switch (fmt) {
    case AV_PIX_FMT_YUV420P10LE:
      shift_x = 1;
      shift_y = 1;
      break;
    case AV_PIX_FMT_YUVA420P10LE:
      shift_x = 1;
      shift_y = 1;
      has_alpha = true;
      break;
    case AV_PIX_FMT_YUV422P10LE:
      shift_x = 1;
      shift_y = 0;
      break;
    case AV_PIX_FMT_YUVA422P10LE:
      shift_x = 1;
      shift_y = 0;
      has_alpha = true;
      break;
    case AV_PIX_FMT_YUV444P10LE:
      shift_x = 0;
      shift_y = 0;
      break;
    case AV_PIX_FMT_YUVA444P10LE:
      shift_x = 0;
      shift_y = 0;
      has_alpha = true;
      break;
    default:
      return false;
  }

  if (frame->data[0] == nullptr || frame->data[1] == nullptr || frame->data[2] == nullptr) {
    return false;
  }

  const hal::MatrixCoefficients matrix = resolve_yuv_matrix(color, /*is_10bit=*/true);
  const hal::ColorRange range =
      (color.range == hal::ColorRange::full) ? hal::ColorRange::full : hal::ColorRange::limited;
  const core::color_math::YuvToRgbCoeffs coeffs =
      core::color_math::yuv_to_rgb_coeffs(matrix, range, /*is_10bit=*/true,
                                          /*is_msb_aligned=*/false);

  bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);

  for (int y = 0; y < h; ++y) {
    const auto* y_row = reinterpret_cast<const std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
    const auto* u_row =
        reinterpret_cast<const std::uint16_t*>(frame->data[1] + (y >> shift_y) * frame->linesize[1]);
    const auto* v_row =
        reinterpret_cast<const std::uint16_t*>(frame->data[2] + (y >> shift_y) * frame->linesize[2]);
    const auto* a_row =
        has_alpha && frame->data[3] != nullptr
            ? reinterpret_cast<const std::uint16_t*>(frame->data[3] + y * frame->linesize[3])
            : nullptr;
    std::uint8_t* dst = bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;

    for (int x = 0; x < w; ++x) {
      const int cx = x >> shift_x;
      const float yn = static_cast<float>(std::min<std::uint16_t>(y_row[x], 1023U)) / 1023.0F;
      const float un = static_cast<float>(std::min<std::uint16_t>(u_row[cx], 1023U)) / 1023.0F;
      const float vn = static_cast<float>(std::min<std::uint16_t>(v_row[cx], 1023U)) / 1023.0F;

      const float yv = (yn - coeffs.y_offset) * coeffs.y_scale;
      const float uv = (un - coeffs.chroma_zero) * coeffs.chroma_scale;
      const float vv = (vn - coeffs.chroma_zero) * coeffs.chroma_scale;

      const float r = std::clamp(yv + coeffs.r_v * vv, 0.0F, 1.0F);
      const float g = std::clamp(yv + coeffs.g_u * uv + coeffs.g_v * vv, 0.0F, 1.0F);
      const float b = std::clamp(yv + coeffs.b_u * uv, 0.0F, 1.0F);
      const std::uint8_t a =
          a_row != nullptr
              ? static_cast<std::uint8_t>(
                    (static_cast<std::uint32_t>(std::min<std::uint16_t>(a_row[x], 1023U)) * 255U +
                     511U) /
                    1023U)
              : 255U;

      pipe.write_bgra8(r, g, b, a, dst + static_cast<std::size_t>(x) * 4U);
    }
  }
  color_handled = pipe.active();
  return true;
}

bool convert_frame_to_bgra(const AVFrame* frame, const hal::ColorInfo& color,
                           const InlineColorPipeline& pipe, std::vector<std::uint8_t>& bgra,
                           bool& color_handled) {
  color_handled = false;
  if (frame == nullptr || frame->width <= 0 || frame->height <= 0) {
    return false;
  }
  const int w = frame->width;
  const int h = frame->height;
  const AVPixelFormat fmt = static_cast<AVPixelFormat>(frame->format);
  bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);

  switch (fmt) {
    case AV_PIX_FMT_BGRA:
      for (int y = 0; y < h; ++y) {
        std::memcpy(bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U,
                    frame->data[0] + y * frame->linesize[0],
                    static_cast<std::size_t>(w) * 4U);
      }
      return true;
    case AV_PIX_FMT_BGR0:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 0];
          dst[x * 4 + 1] = src[x * 4 + 1];
          dst[x * 4 + 2] = src[x * 4 + 2];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_RGBA:
    case AV_PIX_FMT_RGB0: {
      const bool has_alpha = (fmt == AV_PIX_FMT_RGBA);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 2];
          dst[x * 4 + 1] = src[x * 4 + 1];
          dst[x * 4 + 2] = src[x * 4 + 0];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 3] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_ARGB:
    case AV_PIX_FMT_0RGB: {
      const bool has_alpha = (fmt == AV_PIX_FMT_ARGB);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 3];
          dst[x * 4 + 1] = src[x * 4 + 2];
          dst[x * 4 + 2] = src[x * 4 + 1];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 0] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_ABGR:
    case AV_PIX_FMT_0BGR: {
      const bool has_alpha = (fmt == AV_PIX_FMT_ABGR);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 4 + 1];
          dst[x * 4 + 1] = src[x * 4 + 2];
          dst[x * 4 + 2] = src[x * 4 + 3];
          dst[x * 4 + 3] = has_alpha ? src[x * 4 + 0] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGB24:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 3 + 2];
          dst[x * 4 + 1] = src[x * 3 + 1];
          dst[x * 4 + 2] = src[x * 3 + 0];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_BGR24:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = src[x * 3 + 0];
          dst[x * 4 + 1] = src[x * 3 + 1];
          dst[x * 4 + 2] = src[x * 3 + 2];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_GBRP:
    case AV_PIX_FMT_GBRAP: {
      if (frame->data[0] == nullptr || frame->data[1] == nullptr || frame->data[2] == nullptr) {
        return false;
      }
      const bool has_alpha = (fmt == AV_PIX_FMT_GBRAP && frame->data[3] != nullptr);
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* g_row = frame->data[0] + y * frame->linesize[0];
        const std::uint8_t* b_row = frame->data[1] + y * frame->linesize[1];
        const std::uint8_t* r_row = frame->data[2] + y * frame->linesize[2];
        const std::uint8_t* a_row = has_alpha ? (frame->data[3] + y * frame->linesize[3]) : nullptr;
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          dst[x * 4 + 0] = b_row[x];
          dst[x * 4 + 1] = g_row[x];
          dst[x * 4 + 2] = r_row[x];
          dst[x * 4 + 3] = a_row != nullptr ? a_row[x] : 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_GBRP10LE:
    case AV_PIX_FMT_GBRAP10LE: {
      if (frame->data[0] == nullptr || frame->data[1] == nullptr || frame->data[2] == nullptr) {
        return false;
      }
      const bool has_alpha = (fmt == AV_PIX_FMT_GBRAP10LE && frame->data[3] != nullptr);
      for (int y = 0; y < h; ++y) {
        const auto* g_row =
            reinterpret_cast<const std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
        const auto* b_row =
            reinterpret_cast<const std::uint16_t*>(frame->data[1] + y * frame->linesize[1]);
        const auto* r_row =
            reinterpret_cast<const std::uint16_t*>(frame->data[2] + y * frame->linesize[2]);
        const auto* a_row =
            has_alpha
                ? reinterpret_cast<const std::uint16_t*>(frame->data[3] + y * frame->linesize[3])
                : nullptr;
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const float r = static_cast<float>(std::min<std::uint16_t>(r_row[x], 1023U)) / 1023.0F;
          const float g = static_cast<float>(std::min<std::uint16_t>(g_row[x], 1023U)) / 1023.0F;
          const float b = static_cast<float>(std::min<std::uint16_t>(b_row[x], 1023U)) / 1023.0F;
          const std::uint8_t a =
              a_row != nullptr
                  ? static_cast<std::uint8_t>(
                        (static_cast<std::uint32_t>(std::min<std::uint16_t>(a_row[x], 1023U)) *
                             255U +
                         511U) /
                        1023U)
                  : 255U;
          pipe.write_bgra8(r, g, b, a, dst + static_cast<std::size_t>(x) * 4U);
        }
      }
      color_handled = pipe.active();
      return true;
    }
    case AV_PIX_FMT_GRAY8:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t g = src[x];
          dst[x * 4 + 0] = g;
          dst[x * 4 + 1] = g;
          dst[x * 4 + 2] = g;
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    case AV_PIX_FMT_GRAY10LE:
      for (int y = 0; y < h; ++y) {
        const auto* src =
            reinterpret_cast<const std::uint16_t*>(frame->data[0] + y * frame->linesize[0]);
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const float v = static_cast<float>(std::min<std::uint16_t>(src[x], 1023U)) / 1023.0F;
          pipe.write_bgra8(v, v, v, 255U, dst + static_cast<std::size_t>(x) * 4U);
        }
      }
      color_handled = pipe.active();
      return true;
    case AV_PIX_FMT_YA8:
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t g = src[x * 2 + 0];
          dst[x * 4 + 0] = g;
          dst[x * 4 + 1] = g;
          dst[x * 4 + 2] = g;
          dst[x * 4 + 3] = src[x * 2 + 1];
        }
      }
      return true;
    case AV_PIX_FMT_PAL8: {
      const auto* palette = reinterpret_cast<const std::uint32_t*>(frame->data[1]);
      if (palette == nullptr) {
        return false;
      }
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          // FFmpeg PAL8 调色板按本机字节序存为 0xAARRGGBB。
          const std::uint32_t entry = palette[src[x]];
          dst[x * 4 + 0] = static_cast<std::uint8_t>(entry & 0xFFU);
          dst[x * 4 + 1] = static_cast<std::uint8_t>((entry >> 8U) & 0xFFU);
          dst[x * 4 + 2] = static_cast<std::uint8_t>((entry >> 16U) & 0xFFU);
          dst[x * 4 + 3] = static_cast<std::uint8_t>((entry >> 24U) & 0xFFU);
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGBA64BE:
    case AV_PIX_FMT_RGBA64LE: {
      const bool be = (fmt == AV_PIX_FMT_RGBA64BE);
      const int hi_off = be ? 0 : 1;
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t* px = src + x * 8;
          dst[x * 4 + 0] = px[4 + hi_off];
          dst[x * 4 + 1] = px[2 + hi_off];
          dst[x * 4 + 2] = px[0 + hi_off];
          dst[x * 4 + 3] = px[6 + hi_off];
        }
      }
      return true;
    }
    case AV_PIX_FMT_RGB48BE:
    case AV_PIX_FMT_RGB48LE: {
      const bool be = (fmt == AV_PIX_FMT_RGB48BE);
      const int hi_off = be ? 0 : 1;
      for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = frame->data[0] + y * frame->linesize[0];
        std::uint8_t* dst =
            bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4U;
        for (int x = 0; x < w; ++x) {
          const std::uint8_t* px = src + x * 6;
          dst[x * 4 + 0] = px[4 + hi_off];
          dst[x * 4 + 1] = px[2 + hi_off];
          dst[x * 4 + 2] = px[0 + hi_off];
          dst[x * 4 + 3] = 255U;
        }
      }
      return true;
    }
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_YUV422P10LE:
    case AV_PIX_FMT_YUV444P10LE:
    case AV_PIX_FMT_YUVA420P10LE:
    case AV_PIX_FMT_YUVA422P10LE:
    case AV_PIX_FMT_YUVA444P10LE:
      return convert_yuv10_to_bgra(frame, color, pipe, bgra, color_handled);
    default:
      return convert_yuv8_to_bgra(frame, color, pipe, bgra, color_handled);
  }
}

// 按「先水平翻转、再顺时针旋转」应用完整 DisplayOrientation（覆盖 EXIF Orientation 1–8）。
void orient_bgra(std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height,
                 DisplayOrientation orientation) {
  if (orientation.is_identity()) {
    return;
  }
  const std::uint32_t src_w = width;
  const std::uint32_t src_h = height;
  const std::uint32_t dst_w = orientation.swaps_dimensions() ? src_h : src_w;
  const std::uint32_t dst_h = orientation.swaps_dimensions() ? src_w : src_h;
  std::vector<std::uint8_t> oriented(static_cast<std::size_t>(dst_w) *
                                     static_cast<std::size_t>(dst_h) * 4U);
  for (std::uint32_t y = 0; y < src_h; ++y) {
    for (std::uint32_t x = 0; x < src_w; ++x) {
      const std::uint32_t fx = orientation.flip_horizontal ? (src_w - 1U - x) : x;
      const std::uint32_t fy = y;
      std::uint32_t dx = fx;
      std::uint32_t dy = fy;
      if (orientation.rotation_cw == 90) {
        dx = src_h - 1U - fy;
        dy = fx;
      } else if (orientation.rotation_cw == 180) {
        dx = src_w - 1U - fx;
        dy = src_h - 1U - fy;
      } else if (orientation.rotation_cw == 270) {
        dx = fy;
        dy = src_w - 1U - fx;
      }
      const std::size_t src_idx =
          (static_cast<std::size_t>(y) * src_w + static_cast<std::size_t>(x)) * 4U;
      const std::size_t dst_idx =
          (static_cast<std::size_t>(dy) * dst_w + static_cast<std::size_t>(dx)) * 4U;
      std::memcpy(oriented.data() + dst_idx, pixels.data() + src_idx, 4U);
    }
  }
  pixels = std::move(oriented);
  width = dst_w;
  height = dst_h;
}

void downsample_bgra(std::vector<std::uint8_t>& pixels, std::uint32_t& width,
                     std::uint32_t& height, std::uint32_t max_width, std::uint32_t max_height) {
  double scale = 1.0;
  if (max_width > 0 && width > max_width) {
    scale = std::min(scale, static_cast<double>(max_width) / static_cast<double>(width));
  }
  if (max_height > 0 && height > max_height) {
    scale = std::min(scale, static_cast<double>(max_height) / static_cast<double>(height));
  }
  if (scale >= 1.0) {
    return;
  }

  const std::uint32_t dst_w =
      std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::lround(width * scale)));
  const std::uint32_t dst_h =
      std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(std::lround(height * scale)));
  std::vector<std::uint8_t> resized(static_cast<std::size_t>(dst_w) *
                                    static_cast<std::size_t>(dst_h) * 4U);

  const double ratio_x = static_cast<double>(width) / static_cast<double>(dst_w);
  const double ratio_y = static_cast<double>(height) / static_cast<double>(dst_h);
  for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
    const double sy = std::clamp((static_cast<double>(dy) + 0.5) * ratio_y - 0.5, 0.0,
                                 static_cast<double>(height - 1U));
    const auto y0 = static_cast<std::uint32_t>(std::floor(sy));
    const std::uint32_t y1 = std::min(y0 + 1U, height - 1U);
    const double fy = sy - static_cast<double>(y0);

    for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
      const double sx = std::clamp((static_cast<double>(dx) + 0.5) * ratio_x - 0.5, 0.0,
                                   static_cast<double>(width - 1U));
      const auto x0 = static_cast<std::uint32_t>(std::floor(sx));
      const std::uint32_t x1 = std::min(x0 + 1U, width - 1U);
      const double fx = sx - static_cast<double>(x0);

      const std::uint8_t* p00 =
          pixels.data() + (static_cast<std::size_t>(y0) * width + x0) * 4U;
      const std::uint8_t* p10 =
          pixels.data() + (static_cast<std::size_t>(y0) * width + x1) * 4U;
      const std::uint8_t* p01 =
          pixels.data() + (static_cast<std::size_t>(y1) * width + x0) * 4U;
      const std::uint8_t* p11 =
          pixels.data() + (static_cast<std::size_t>(y1) * width + x1) * 4U;

      const double w00 = (1.0 - fx) * (1.0 - fy);
      const double w10 = fx * (1.0 - fy);
      const double w01 = (1.0 - fx) * fy;
      const double w11 = fx * fy;

      std::uint8_t* dst =
          resized.data() + (static_cast<std::size_t>(dy) * dst_w + dx) * 4U;
      for (int c = 0; c < 4; ++c) {
        const double val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        dst[c] = clamp_u8(static_cast<int>(std::lround(val)));
      }
    }
  }
  pixels = std::move(resized);
  width = dst_w;
  height = dst_h;
}

}  // namespace

core::BufferHandle FFmpegSoftImageDecoder::allocate_buffer(std::size_t bytes) {
  std::lock_guard<std::mutex> lock(pool_mutex_);
  auto& pool = pools_[bytes];
  if (!pool) {
    // 静态图片解码后长期缓存于上层，不需要在解码器内囤积空闲块。
    pool = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(bytes), 0);
  }
  return pool->acquire();
}

core::Expected<hal::DecodedImage> FFmpegSoftImageDecoder::decode_file(
    std::string_view path, const hal::ImageDecodeOptions& options) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }

  FormatGuard fmt_guard;
  const std::string path_str(path);
  if (avformat_open_input(&fmt_guard.ctx, path_str.c_str(), nullptr, nullptr) < 0) {
    return ErrorCode::container_open_failed;
  }
  if (avformat_find_stream_info(fmt_guard.ctx, nullptr) < 0) {
    return ErrorCode::container_read_failed;
  }

  const int stream_index = select_primary_image_stream(fmt_guard.ctx);
  if (stream_index < 0) {
    return ErrorCode::unsupported_format;
  }

  AVStream* stream = fmt_guard.ctx->streams[stream_index];
  const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
  if (codec == nullptr) {
    return ErrorCode::unsupported_format;
  }

  CodecGuard codec_guard;
  codec_guard.ctx = avcodec_alloc_context3(codec);
  if (codec_guard.ctx == nullptr) {
    return ErrorCode::decode_failed;
  }
  if (avcodec_parameters_to_context(codec_guard.ctx, stream->codecpar) < 0) {
    return ErrorCode::decode_failed;
  }
  if (avcodec_open2(codec_guard.ctx, codec, nullptr) < 0) {
    return ErrorCode::decode_failed;
  }

  PacketGuard pkt_guard;
  pkt_guard.pkt = av_packet_alloc();
  FrameGuard frame_guard;
  frame_guard.frame = av_frame_alloc();
  if (pkt_guard.pkt == nullptr || frame_guard.frame == nullptr) {
    return ErrorCode::decode_failed;
  }

  bool got_frame = false;
  while (!got_frame && av_read_frame(fmt_guard.ctx, pkt_guard.pkt) >= 0) {
    if (pkt_guard.pkt->stream_index == stream_index) {
      const int send_ret = avcodec_send_packet(codec_guard.ctx, pkt_guard.pkt);
      if (send_ret >= 0) {
        const int recv_ret = avcodec_receive_frame(codec_guard.ctx, frame_guard.frame);
        if (recv_ret == 0) {
          got_frame = true;
        }
      }
    }
    av_packet_unref(pkt_guard.pkt);
  }
  if (!got_frame) {
    // 某些单帧图像解码器（如 PNG/WebP）需要 drain 才吐出首帧。
    if (avcodec_send_packet(codec_guard.ctx, nullptr) >= 0) {
      if (avcodec_receive_frame(codec_guard.ctx, frame_guard.frame) == 0) {
        got_frame = true;
      }
    }
  }
  if (!got_frame) {
    return ErrorCode::decode_failed;
  }

  const hal::ColorInfo frame_color = resolve_frame_color(frame_guard.frame, stream);
  const std::optional<hal::HdrStaticMetadata> hdr_meta =
      extract_frame_hdr_metadata(frame_guard.frame, stream);
  const std::optional<core::icc::IccRgbProfile> icc_profile =
      extract_icc_profile(frame_guard.frame, stream);
  const InlineColorPipeline cicp_pipe =
      InlineColorPipeline::make(frame_color, hdr_meta, icc_profile.has_value());

  std::vector<std::uint8_t> bgra;
  bool color_handled = false;
  if (!convert_frame_to_bgra(frame_guard.frame, frame_color, cicp_pipe, bgra, color_handled)) {
    return ErrorCode::unsupported_format;
  }

  // 若转换阶段尚未内联完成色彩转换，在此统一应用 ICC 或 CICP 转换至 sRGB BGRA8。
  if (!color_handled) {
    if (icc_profile.has_value()) {
      if (!core::icc::is_effectively_srgb(*icc_profile)) {
        core::icc::apply_icc_to_bgra8(bgra.data(), bgra.size() / 4U, *icc_profile,
                                      /*preserve_straight_alpha=*/true);
      }
    } else if (cicp_pipe.active()) {
      apply_cicp_pipeline_to_bgra8(bgra, cicp_pipe);
    }
  }

  auto width = static_cast<std::uint32_t>(frame_guard.frame->width);
  auto height = static_cast<std::uint32_t>(frame_guard.frame->height);
  const DisplayOrientation orientation = resolve_frame_orientation(frame_guard.frame, stream);
  orient_bgra(bgra, width, height, orientation);
  downsample_bgra(bgra, width, height, options.max_width, options.max_height);

  core::BufferHandle handle = allocate_buffer(bgra.size());
  if (!handle.valid()) {
    return ErrorCode::decode_failed;
  }
  std::memcpy(handle.data(), bgra.data(), bgra.size());

  hal::DecodedImage out;
  out.frame = core::FrameRef(std::move(handle));
  out.width = width;
  out.height = height;
  out.stride = width * 4U;
  out.format = hal::PixelFormat::bgra8;
  out.color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                             hal::MatrixCoefficients::identity, hal::ColorRange::full,
                             hal::BitDepth::bit8, hal::AlphaMode::straight};
  return out;
}

}  // namespace yacut::ffmpeg
