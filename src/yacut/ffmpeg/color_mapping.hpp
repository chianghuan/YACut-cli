// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 内部色彩枚举映射工具：仅供 src/yacut/ffmpeg/*.cpp 使用，禁止被公开头包含。

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "yacut/hal/media_info.hpp"

namespace yacut::ffmpeg {

inline hal::ColorPrimaries map_av_color_primaries(AVColorPrimaries primaries) noexcept {
  switch (primaries) {
    case AVCOL_PRI_BT709:
      return hal::ColorPrimaries::bt709;
    case AVCOL_PRI_BT470BG:
    case AVCOL_PRI_SMPTE170M:
    case AVCOL_PRI_SMPTE240M:
      return hal::ColorPrimaries::bt601;
    case AVCOL_PRI_SMPTE432:
    case AVCOL_PRI_SMPTE431:
      return hal::ColorPrimaries::display_p3;
    case AVCOL_PRI_BT2020:
      return hal::ColorPrimaries::bt2020;
    default:
      return hal::ColorPrimaries::unspecified;
  }
}

inline hal::TransferFunction map_av_color_transfer(AVColorTransferCharacteristic trc) noexcept {
  switch (trc) {
    case AVCOL_TRC_BT709:
    case AVCOL_TRC_SMPTE170M:
    case AVCOL_TRC_BT2020_10:
    case AVCOL_TRC_BT2020_12:
    case AVCOL_TRC_GAMMA22:
    case AVCOL_TRC_GAMMA28:
      return hal::TransferFunction::sdr;
    case AVCOL_TRC_IEC61966_2_1:
      return hal::TransferFunction::srgb;
    case AVCOL_TRC_LINEAR:
      return hal::TransferFunction::linear;
    case AVCOL_TRC_SMPTE2084:
      return hal::TransferFunction::pq;
    case AVCOL_TRC_ARIB_STD_B67:
      return hal::TransferFunction::hlg;
    default:
      return hal::TransferFunction::unspecified;
  }
}

inline hal::MatrixCoefficients map_av_color_matrix(AVColorSpace space) noexcept {
  switch (space) {
    case AVCOL_SPC_RGB:
      return hal::MatrixCoefficients::identity;
    case AVCOL_SPC_BT709:
      return hal::MatrixCoefficients::bt709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
    case AVCOL_SPC_FCC:
    case AVCOL_SPC_SMPTE240M:
      return hal::MatrixCoefficients::bt601;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
      return hal::MatrixCoefficients::bt2020_ncl;
    default:
      return hal::MatrixCoefficients::unspecified;
  }
}

inline hal::ColorRange map_av_color_range(AVColorRange range, AVPixelFormat pix_fmt) noexcept {
  const bool is_yuvj =
      pix_fmt == AV_PIX_FMT_YUVJ420P || pix_fmt == AV_PIX_FMT_YUVJ422P ||
      pix_fmt == AV_PIX_FMT_YUVJ444P || pix_fmt == AV_PIX_FMT_YUVJ440P;
  if (range == AVCOL_RANGE_JPEG || is_yuvj) {
    return hal::ColorRange::full;
  }
  if (range == AVCOL_RANGE_MPEG) {
    return hal::ColorRange::limited;
  }
  return hal::ColorRange::unspecified;
}

inline AVColorPrimaries to_av_color_primaries(hal::ColorPrimaries primaries) noexcept {
  switch (primaries) {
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

inline AVColorTransferCharacteristic to_av_color_transfer(hal::TransferFunction transfer) noexcept {
  switch (transfer) {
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

inline AVColorSpace to_av_color_space(hal::MatrixCoefficients matrix,
                                      bool identity_as_unspecified = false) noexcept {
  switch (matrix) {
    case hal::MatrixCoefficients::bt709:
      return AVCOL_SPC_BT709;
    case hal::MatrixCoefficients::bt601:
      return AVCOL_SPC_SMPTE170M;
    case hal::MatrixCoefficients::bt2020_ncl:
      return AVCOL_SPC_BT2020_NCL;
    case hal::MatrixCoefficients::smpte2085:
      return AVCOL_SPC_SMPTE2085;
    case hal::MatrixCoefficients::identity:
      return identity_as_unspecified ? AVCOL_SPC_UNSPECIFIED : AVCOL_SPC_RGB;
    case hal::MatrixCoefficients::unspecified:
      return AVCOL_SPC_UNSPECIFIED;
  }
  return AVCOL_SPC_UNSPECIFIED;
}

inline AVColorRange to_av_color_range(hal::ColorRange range) noexcept {
  switch (range) {
    case hal::ColorRange::limited:
      return AVCOL_RANGE_MPEG;
    case hal::ColorRange::full:
      return AVCOL_RANGE_JPEG;
    case hal::ColorRange::unspecified:
      return AVCOL_RANGE_UNSPECIFIED;
  }
  return AVCOL_RANGE_UNSPECIFIED;
}

// 为视频编码器补全未指定的色彩描述字段（默认 BT.709 SDR Limited）。
inline hal::ColorInfo normalize_encoder_color(
    const hal::ColorInfo& input_color,
    hal::BitDepth default_bit_depth = hal::BitDepth::bit8) noexcept {
  hal::ColorInfo color = input_color;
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
    color.bit_depth = default_bit_depth;
  }
  return color;
}

inline hal::BitDepth map_av_bit_depth(AVPixelFormat pix_fmt) noexcept {
  if (pix_fmt == AV_PIX_FMT_NONE) {
    return hal::BitDepth::unknown;
  }
  if (const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt);
      desc != nullptr && desc->nb_components > 0) {
    const int depth = desc->comp[0].depth;
    if (depth == 16 && (desc->flags & AV_PIX_FMT_FLAG_FLOAT) != 0) {
      return hal::BitDepth::float16;
    }
    if (depth == 10) {
      return hal::BitDepth::bit10;
    }
    if (depth >= 12) {
      return hal::BitDepth::bit12;
    }
    if (depth > 8) {
      return hal::BitDepth::bit10;
    }
    return hal::BitDepth::bit8;
  }
  if (pix_fmt == AV_PIX_FMT_YUV420P10LE || pix_fmt == AV_PIX_FMT_P010LE) {
    return hal::BitDepth::bit10;
  }
  return hal::BitDepth::bit8;
}

inline bool av_pix_fmt_has_alpha(AVPixelFormat pix_fmt) noexcept {
  if (pix_fmt == AV_PIX_FMT_NONE) {
    return false;
  }
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt);
  return desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0;
}

inline hal::ColorInfo extract_av_color_info(AVColorPrimaries primaries,
                                            AVColorTransferCharacteristic trc,
                                            AVColorSpace space, AVColorRange range,
                                            AVPixelFormat pix_fmt) noexcept {
  hal::ColorInfo out{
      map_av_color_primaries(primaries),
      map_av_color_transfer(trc),
      map_av_color_matrix(space),
      map_av_color_range(range, pix_fmt),
      map_av_bit_depth(pix_fmt),
      hal::AlphaMode::straight,
  };
  return out;
}

inline std::optional<hal::SideDataType> map_av_side_data_type(AVPacketSideDataType type) noexcept {
  switch (type) {
    case AV_PKT_DATA_CONTENT_LIGHT_LEVEL:
      return hal::SideDataType::hdr_static_metadata;
    case AV_PKT_DATA_MASTERING_DISPLAY_METADATA:
      return hal::SideDataType::mastering_display;
#ifdef AV_PKT_DATA_DOVI_RPU_BUFFER
    case AV_PKT_DATA_DOVI_RPU_BUFFER:
      return hal::SideDataType::dolby_vision_rpu;
#endif
#ifdef AV_PKT_DATA_DOVI_CONF
    case AV_PKT_DATA_DOVI_CONF:
      return hal::SideDataType::dolby_vision_config;
#endif
    case AV_PKT_DATA_SKIP_SAMPLES:
      return hal::SideDataType::skip_samples;
    case AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL:
      return hal::SideDataType::matroska_block_additional;
    default:
      return std::nullopt;
  }
}

struct ExtractedStreamSideData {
  std::optional<hal::HdrStaticMetadata> hdr_metadata;
  std::optional<hal::DolbyVisionInfo> dolby_vision;
  std::vector<hal::OwnedSideData> raw_entries;
};

namespace detail {

inline void parse_content_light_level(const std::uint8_t* data, std::size_t size,
                                      hal::HdrStaticMetadata& hdr, bool& has_hdr) noexcept {
  if (data == nullptr || size < sizeof(AVContentLightMetadata)) {
    return;
  }
  AVContentLightMetadata cll{};
  std::memcpy(&cll, data, sizeof(cll));
  if (cll.MaxCLL > 0) {
    hdr.max_content_light_level = static_cast<float>(cll.MaxCLL);
    has_hdr = true;
  }
  if (cll.MaxFALL > 0) {
    hdr.max_frame_average_light_level = static_cast<float>(cll.MaxFALL);
    has_hdr = true;
  }
}

inline void parse_mastering_display_metadata(const std::uint8_t* data, std::size_t size,
                                             hal::HdrStaticMetadata& hdr, bool& has_hdr) noexcept {
  if (data == nullptr || size < sizeof(AVMasteringDisplayMetadata)) {
    return;
  }
  AVMasteringDisplayMetadata mdm{};
  std::memcpy(&mdm, data, sizeof(mdm));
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

}  // namespace detail

// 从 AVFrame 级 side data 提取 HDR 静态元数据（clli / mdcv）。
inline std::optional<hal::HdrStaticMetadata> extract_frame_hdr_metadata(
    const AVFrame* frame) noexcept {
  if (frame == nullptr) {
    return std::nullopt;
  }
  hal::HdrStaticMetadata hdr{};
  bool has_hdr = false;
  if (const AVFrameSideData* cll_sd =
          av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
      cll_sd != nullptr) {
    detail::parse_content_light_level(cll_sd->data, static_cast<std::size_t>(cll_sd->size), hdr,
                                      has_hdr);
  }
  if (const AVFrameSideData* mdm_sd =
          av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
      mdm_sd != nullptr) {
    detail::parse_mastering_display_metadata(mdm_sd->data, static_cast<std::size_t>(mdm_sd->size),
                                             hdr, has_hdr);
  }
  if (has_hdr && hdr.valid()) {
    return hdr;
  }
  return std::nullopt;
}

// 从 AVCodecParameters::coded_side_data 提取流级 HDR 静态元数据（mdcv / clli）与 Dolby Vision 配置。
inline ExtractedStreamSideData extract_coded_side_data(const AVPacketSideData* entries,
                                                       int count) {
  ExtractedStreamSideData result;
  if (entries == nullptr || count <= 0) {
    return result;
  }
  hal::HdrStaticMetadata hdr{};
  bool has_hdr = false;
  for (int i = 0; i < count; ++i) {
    const AVPacketSideData& sd = entries[i];
    if (sd.data == nullptr || sd.size == 0) {
      continue;
    }
    if (const auto mapped = map_av_side_data_type(sd.type); mapped.has_value()) {
      result.raw_entries.push_back(hal::OwnedSideData{
          *mapped,
          std::vector<std::uint8_t>(sd.data, sd.data + sd.size),
      });
    }
    if (sd.type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL) {
      detail::parse_content_light_level(sd.data, sd.size, hdr, has_hdr);
    } else if (sd.type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA) {
      detail::parse_mastering_display_metadata(sd.data, sd.size, hdr, has_hdr);
    }
#ifdef AV_PKT_DATA_DOVI_CONF
    else if (sd.type == AV_PKT_DATA_DOVI_CONF &&
             sd.size >= sizeof(AVDOVIDecoderConfigurationRecord)) {
      AVDOVIDecoderConfigurationRecord dovi{};
      std::memcpy(&dovi, sd.data, sizeof(dovi));
      hal::DolbyVisionInfo info;
      info.profile = dovi.dv_profile;
      info.level = dovi.dv_level;
      info.bl_signal_compatibility_id = dovi.dv_bl_signal_compatibility_id;
      info.rpu_present = dovi.rpu_present_flag != 0;
      info.el_present = dovi.el_present_flag != 0;
      info.bl_present = dovi.bl_present_flag != 0;
      result.dolby_vision = info;
    }
#endif
  }
  if (has_hdr && hdr.valid()) {
    result.hdr_metadata = hdr;
  }
  return result;
}

// 保留 base 中已显式指定的字段，未指定字段由 fallback 补全。
inline hal::ColorInfo merge_unspecified_color(const hal::ColorInfo& base,
                                              const hal::ColorInfo& fallback) noexcept {
  hal::ColorInfo out = base;
  if (out.primaries == hal::ColorPrimaries::unspecified) {
    out.primaries = fallback.primaries;
  }
  if (out.transfer == hal::TransferFunction::unspecified) {
    out.transfer = fallback.transfer;
  }
  if ((out.matrix == hal::MatrixCoefficients::unspecified ||
       out.matrix == hal::MatrixCoefficients::identity) &&
      fallback.matrix != hal::MatrixCoefficients::unspecified &&
      fallback.matrix != hal::MatrixCoefficients::identity) {
    out.matrix = fallback.matrix;
  }
  if (out.range == hal::ColorRange::unspecified) {
    out.range = fallback.range;
  }
  if (out.bit_depth == hal::BitDepth::unknown) {
    out.bit_depth = fallback.bit_depth;
  }
  return out;
}

}  // namespace yacut::ffmpeg
