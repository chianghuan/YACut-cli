// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// FFmpeg 内部色彩枚举映射工具：仅供 src/yacut/ffmpeg/*.cpp 使用，禁止被公开头包含。

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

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
    if (sd.type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL &&
        sd.size >= sizeof(AVContentLightMetadata)) {
      AVContentLightMetadata cll{};
      std::memcpy(&cll, sd.data, sizeof(cll));
      if (cll.MaxCLL > 0) {
        hdr.max_content_light_level = static_cast<float>(cll.MaxCLL);
        has_hdr = true;
      }
      if (cll.MaxFALL > 0) {
        hdr.max_frame_average_light_level = static_cast<float>(cll.MaxFALL);
        has_hdr = true;
      }
    } else if (sd.type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA &&
               sd.size >= sizeof(AVMasteringDisplayMetadata)) {
      AVMasteringDisplayMetadata mdm{};
      std::memcpy(&mdm, sd.data, sizeof(mdm));
      if (mdm.has_luminance != 0) {
        if (mdm.max_luminance.den > 0) {
          hdr.mastering_max_luminance =
              static_cast<float>(av_q2d(mdm.max_luminance));
          has_hdr = true;
        }
        if (mdm.min_luminance.den > 0) {
          hdr.mastering_min_luminance =
              static_cast<float>(av_q2d(mdm.min_luminance));
          has_hdr = true;
        }
      }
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
