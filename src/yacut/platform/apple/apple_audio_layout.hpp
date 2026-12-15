// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Apple AudioToolbox / CoreAudio 共享辅助：
// 1. MP4 esds magic cookie 与原始 AudioSpecificConfig (ASC) 互转（纯 C++，无平台头依赖）；
// 2. AAC AudioSpecificConfig 基础采样率/声道数解析；
// 3. yacut::core::ChannelLayout <-> CoreAudio AudioChannelLayout 映射（仅在 __APPLE__ 下启用）。

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "yacut/core/audio_layout.hpp"

#if defined(__APPLE__)
#include <CoreAudio/CoreAudioTypes.h>
#endif

namespace yacut::platform::apple {

// CoreAudio AudioChannelBitmap 与 SMPTE / WAVE / core::channel_bit 低 18 位（bit 0..17）1-to-1 对应。
inline constexpr std::uint64_t kAppleChannelBitmapMask = 0x3FFFFULL;

// 提取可安全映射为 CoreAudio AudioChannelBitmap 的 32 位位掩码；若含高位或与声道数不一致则返回 0。
inline constexpr std::uint32_t channel_layout_to_apple_bitmap(
    const core::ChannelLayout& layout) noexcept {
  if (layout.channels == 0) {
    return 0;
  }
  const std::uint64_t mask = layout.effective_mask();
  if (mask == 0 || (mask & ~kAppleChannelBitmapMask) != 0) {
    return 0;
  }
  if (static_cast<std::uint32_t>(std::popcount(mask)) != layout.channels) {
    return 0;
  }
  return static_cast<std::uint32_t>(mask);
}

namespace detail {

// 按 ISO/IEC 14496-1 BaseDescriptor 规则写入 1..4 字节可扩展长度（大端 7-bit 编码，高位 0x80 续传）。
inline void append_mp4_descriptor_length(std::vector<std::uint8_t>& out, std::size_t length) {
  if (length >= (1ULL << 21)) {
    out.push_back(static_cast<std::uint8_t>(((length >> 21) & 0x7FU) | 0x80U));
  }
  if (length >= (1ULL << 14)) {
    out.push_back(static_cast<std::uint8_t>(((length >> 14) & 0x7FU) | 0x80U));
  }
  if (length >= (1ULL << 7)) {
    out.push_back(static_cast<std::uint8_t>(((length >> 7) & 0x7FU) | 0x80U));
  }
  out.push_back(static_cast<std::uint8_t>(length & 0x7FU));
}

// 读取 ISO/IEC 14496-1 1..4 字节可扩展描述符长度（兼容 1 字节紧凑形式与 Apple 4 字节 0x80 填充形式）。
inline bool read_mp4_descriptor_length(std::span<const std::uint8_t> data, std::size_t& pos,
                                       std::size_t& out_length) noexcept {
  std::size_t length = 0;
  for (int index = 0; index < 4; ++index) {
    if (pos >= data.size()) {
      return false;
    }
    const std::uint8_t byte = data[pos++];
    length = (length << 7) | static_cast<std::size_t>(byte & 0x7FU);
    if ((byte & 0x80U) == 0) {
      out_length = length;
      return true;
    }
  }
  return false;
}

inline void append_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

}  // namespace detail

// 将原始 MPEG-4 AudioSpecificConfig (ASC) 包装为标准 ES_Descriptor (tag 0x03) 字节串，
// 供 Apple AudioConverter 的 kAudioConverterDecompressionMagicCookie 使用。
inline std::vector<std::uint8_t> build_esds_from_asc(std::span<const std::uint8_t> asc,
                                                     std::uint32_t max_bitrate = 0,
                                                     std::uint32_t avg_bitrate = 0) {
  if (asc.empty() || asc.size() > 0x0FFFFFFFU) {
    return {};
  }

  // DecoderSpecificInfo (tag 0x05)
  std::vector<std::uint8_t> dsi;
  dsi.reserve(5 + asc.size());
  dsi.push_back(0x05U);
  detail::append_mp4_descriptor_length(dsi, asc.size());
  dsi.insert(dsi.end(), asc.begin(), asc.end());

  // DecoderConfigDescriptor (tag 0x04)
  // 13 字节定长头：objectTypeIndication(1)=0x40, streamType(1)=0x15, bufferSizeDB(3), maxBitrate(4), avgBitrate(4)
  const std::size_t dec_cfg_payload_size = 13 + dsi.size();
  std::vector<std::uint8_t> dec_cfg;
  dec_cfg.reserve(5 + dec_cfg_payload_size);
  dec_cfg.push_back(0x04U);
  detail::append_mp4_descriptor_length(dec_cfg, dec_cfg_payload_size);
  dec_cfg.push_back(0x40U);  // MPEG-4 Audio (ISO/IEC 14496-3)
  dec_cfg.push_back(0x15U);  // streamType=5 (AudioStream) << 2 | upStream=0 | reserved=1
  dec_cfg.push_back(0x00U);  // bufferSizeDB[0]
  dec_cfg.push_back(0x00U);  // bufferSizeDB[1]
  dec_cfg.push_back(0x00U);  // bufferSizeDB[2]
  detail::append_be32(dec_cfg, max_bitrate);
  detail::append_be32(dec_cfg, avg_bitrate);
  dec_cfg.insert(dec_cfg.end(), dsi.begin(), dsi.end());

  // SLConfigDescriptor (tag 0x06): predefined = 0x02 (MP4)
  constexpr std::uint8_t kSlConfig[] = {0x06U, 0x01U, 0x02U};

  // ES_Descriptor (tag 0x03): ES_ID(2) + flags(1) + DecoderConfigDescriptor + SLConfigDescriptor
  const std::size_t es_payload_size = 3 + dec_cfg.size() + sizeof(kSlConfig);
  std::vector<std::uint8_t> esds;
  esds.reserve(5 + es_payload_size);
  esds.push_back(0x03U);
  detail::append_mp4_descriptor_length(esds, es_payload_size);
  esds.push_back(0x00U);  // ES_ID high
  esds.push_back(0x00U);  // ES_ID low
  esds.push_back(0x00U);  // flags (no streamDependence / URL / OCR)
  esds.insert(esds.end(), dec_cfg.begin(), dec_cfg.end());
  esds.insert(esds.end(), std::begin(kSlConfig), std::end(kSlConfig));
  return esds;
}

// 从 AudioConverter / MP4 的 esds magic cookie 提取原始 AudioSpecificConfig (tag 0x05 负载)。
// - 若不以 0x03（或 4 字节 0x00 fullbox 头 + 0x03）开头，视作原始 ASC 直接原样透传；
// - 支持 1..4 字节可扩展长度与 ES_Descriptor 可选字段（streamDependence / URL / OCR）。
inline std::vector<std::uint8_t> extract_asc_from_esds(std::span<const std::uint8_t> cookie) {
  if (cookie.empty()) {
    return {};
  }

  std::size_t pos = 0;
  if (cookie.size() >= 5 && cookie[0] == 0x00U && cookie[1] == 0x00U && cookie[2] == 0x00U &&
      cookie[3] == 0x00U && cookie[4] == 0x03U) {
    pos = 4;
  } else if (cookie[0] != 0x03U) {
    return std::vector<std::uint8_t>(cookie.begin(), cookie.end());
  }

  // 解析 ES_Descriptor (0x03)
  ++pos;  // skip tag 0x03
  std::size_t es_len = 0;
  if (!detail::read_mp4_descriptor_length(cookie, pos, es_len) || es_len > cookie.size() - pos) {
    return {};
  }
  const std::size_t es_end = pos + es_len;
  if (es_end - pos < 3) {
    return {};
  }
  pos += 2;  // ES_ID
  const std::uint8_t flags = cookie[pos++];

  if ((flags & 0x80U) != 0) {  // streamDependenceFlag
    if (es_end - pos < 2) {
      return {};
    }
    pos += 2;
  }
  if ((flags & 0x40U) != 0) {  // URL_Flag
    if (pos >= es_end) {
      return {};
    }
    const std::size_t url_len = cookie[pos++];
    if (url_len > es_end - pos) {
      return {};
    }
    pos += url_len;
  }
  if ((flags & 0x20U) != 0) {  // OCRstreamFlag
    if (es_end - pos < 2) {
      return {};
    }
    pos += 2;
  }

  // 在 ES_Descriptor 子描述符中查找 DecoderConfigDescriptor (0x04)
  while (pos < es_end) {
    const std::uint8_t child_tag = cookie[pos++];
    std::size_t child_len = 0;
    if (!detail::read_mp4_descriptor_length(cookie, pos, child_len) || child_len > es_end - pos) {
      return {};
    }
    const std::size_t child_end = pos + child_len;
    if (child_tag == 0x04U) {
      if (child_len < 13) {
        return {};
      }
      std::size_t sub_pos = pos + 13;
      while (sub_pos < child_end) {
        const std::uint8_t sub_tag = cookie[sub_pos++];
        std::size_t sub_len = 0;
        if (!detail::read_mp4_descriptor_length(cookie, sub_pos, sub_len) ||
            sub_len > child_end - sub_pos) {
          return {};
        }
        if (sub_tag == 0x05U) {
          return std::vector<std::uint8_t>(
              cookie.begin() + static_cast<std::ptrdiff_t>(sub_pos),
              cookie.begin() + static_cast<std::ptrdiff_t>(sub_pos + sub_len));
        }
        sub_pos += sub_len;
      }
    }
    pos = child_end;
  }
  return {};
}

// 从原始 AAC AudioSpecificConfig（至少 2 字节）提取采样率与声道数（ISO/IEC 14496-3）。
struct AacAscInfo {
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  core::ChannelLayout channel_layout{};
  bool valid = false;
};

inline AacAscInfo parse_aac_asc(std::span<const std::uint8_t> asc) noexcept {
  AacAscInfo info{};
  if (asc.size() < 2) {
    return info;
  }

  std::size_t bit_pos = 0;
  const std::size_t total_bits = asc.size() * 8;
  auto read_bits = [&](std::size_t count, std::uint32_t& out_val) noexcept -> bool {
    if (count == 0 || count > 32 || bit_pos + count > total_bits) {
      return false;
    }
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t byte_idx = bit_pos / 8;
      const std::size_t bit_in_byte = 7 - (bit_pos % 8);
      value = (value << 1) | static_cast<std::uint32_t>((asc[byte_idx] >> bit_in_byte) & 0x01U);
      ++bit_pos;
    }
    out_val = value;
    return true;
  };

  std::uint32_t audio_object_type = 0;
  if (!read_bits(5, audio_object_type)) {
    return info;
  }
  if (audio_object_type == 31U) {
    std::uint32_t ext = 0;
    if (!read_bits(6, ext)) {
      return info;
    }
    audio_object_type = 32U + ext;
  }
  (void)audio_object_type;

  std::uint32_t sr_index = 0;
  if (!read_bits(4, sr_index)) {
    return info;
  }
  static constexpr std::uint32_t kSamplingFrequencies[13] = {
      96000U, 88200U, 64000U, 48000U, 44100U, 32000U, 24000U,
      22050U, 16000U, 12000U, 11025U, 8000U,  7350U,
  };
  if (sr_index < 13U) {
    info.sample_rate = kSamplingFrequencies[sr_index];
  } else if (sr_index == 15U) {
    if (!read_bits(24, info.sample_rate)) {
      return info;
    }
  } else {
    return info;
  }

  std::uint32_t ch_cfg = 0;
  if (!read_bits(4, ch_cfg)) {
    return info;
  }
  switch (ch_cfg) {
    case 1U:
      info.channel_count = 1;
      info.channel_layout = core::ChannelLayout::mono();
      break;
    case 2U:
      info.channel_count = 2;
      info.channel_layout = core::ChannelLayout::stereo();
      break;
    case 3U:
      info.channel_count = 3;
      info.channel_layout = core::ChannelLayout::layout_3_0();
      break;
    case 4U:
      info.channel_count = 4;
      info.channel_layout = core::ChannelLayout::surround_4_0();
      break;
    case 5U:
      info.channel_count = 5;
      info.channel_layout = core::ChannelLayout::surround_5_0();
      break;
    case 6U:
      info.channel_count = 6;
      info.channel_layout = core::ChannelLayout::surround_5_1();
      break;
    case 7U:
      info.channel_count = 8;
      info.channel_layout = core::ChannelLayout::surround_7_1();
      break;
    default:
      // 0 = defined in program_config_element; 8..15 reserved.
      break;
  }
  info.valid = (info.sample_rate > 0);
  return info;
}

#if defined(__APPLE__)

// 将 core::ChannelLayout 转换为 CoreAudio AudioChannelLayout（优先使用 kAudioChannelLayoutTag_UseChannelBitmap，
// 其声道顺序与 core::channel_bit 一致，严格按位由低到高排列）。
inline AudioChannelLayout to_apple_channel_layout(const core::ChannelLayout& layout) noexcept {
  AudioChannelLayout acl{};
  const std::uint32_t bitmap = channel_layout_to_apple_bitmap(layout);
  if (bitmap != 0) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelBitmap;
    acl.mChannelBitmap = static_cast<AudioChannelBitmap>(bitmap);
    acl.mNumberChannelDescriptions = 0;
    return acl;
  }
  if (layout.channels > 0) {
    acl.mChannelLayoutTag =
        kAudioChannelLayoutTag_DiscreteInOrder | static_cast<UInt32>(layout.channels & 0xFFFFU);
    acl.mChannelBitmap = static_cast<AudioChannelBitmap>(0);
    acl.mNumberChannelDescriptions = 0;
    return acl;
  }
  acl.mChannelLayoutTag = kAudioChannelLayoutTag_Unknown;
  acl.mChannelBitmap = static_cast<AudioChannelBitmap>(0);
  acl.mNumberChannelDescriptions = 0;
  return acl;
}

// 将常见声道布局映射为 Apple 编码器广泛兼容的标准 AudioChannelLayoutTag（如 AAC 5.1/7.1），
// 若无匹配标准标签则回落至 to_apple_channel_layout()。
inline AudioChannelLayout to_apple_standard_channel_layout(
    const core::ChannelLayout& layout) noexcept {
  AudioChannelLayout acl{};
  acl.mChannelBitmap = static_cast<AudioChannelBitmap>(0);
  acl.mNumberChannelDescriptions = 0;

  const std::uint64_t mask = layout.effective_mask();
  if (layout.channels == 1 && mask == core::ChannelLayout::mono().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_Mono;
    return acl;
  }
  if (layout.channels == 2 && mask == core::ChannelLayout::stereo().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
    return acl;
  }
  if (layout.channels == 3 && mask == core::ChannelLayout::layout_3_0().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_3_0_A;
    return acl;
  }
  if (layout.channels == 3 && mask == core::ChannelLayout::layout_2_1().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_DVD_4;
    return acl;
  }
  if (layout.channels == 4 && mask == core::ChannelLayout::quad().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_Quadraphonic;
    return acl;
  }
  if (layout.channels == 4 && mask == core::ChannelLayout::surround_4_0().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_4_0_A;
    return acl;
  }
  if (layout.channels == 5 && mask == core::ChannelLayout::surround_5_0().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_0_A;
    return acl;
  }
  if (layout.channels == 6 &&
      (mask == core::ChannelLayout::surround_5_1().mask ||
       mask == core::ChannelLayout::surround_5_1_side().mask)) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_1_A;
    return acl;
  }
  if (layout.channels == 8 && mask == core::ChannelLayout::surround_7_1().mask) {
    acl.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_7_1_C;
    return acl;
  }
  return to_apple_channel_layout(layout);
}

inline std::uint64_t apple_channel_label_to_bit(AudioChannelLabel label) noexcept {
  namespace cb = core::channel_bit;
  switch (label) {
    case kAudioChannelLabel_Left:
      return cb::front_left;
    case kAudioChannelLabel_Right:
      return cb::front_right;
    case kAudioChannelLabel_Center:
    case kAudioChannelLabel_Mono:
      return cb::front_center;
    case kAudioChannelLabel_LFEScreen:
      return cb::low_frequency;
    case kAudioChannelLabel_LeftSurround:
      return cb::back_left;
    case kAudioChannelLabel_RightSurround:
      return cb::back_right;
    case kAudioChannelLabel_LeftCenter:
      return cb::front_left_of_center;
    case kAudioChannelLabel_RightCenter:
      return cb::front_right_of_center;
    case kAudioChannelLabel_CenterSurround:
      return cb::back_center;
    case kAudioChannelLabel_LeftSurroundDirect:
      return cb::side_left;
    case kAudioChannelLabel_RightSurroundDirect:
      return cb::side_right;
    case kAudioChannelLabel_TopCenterSurround:
      return cb::top_center;
    case kAudioChannelLabel_VerticalHeightLeft:
      return cb::top_front_left;
    case kAudioChannelLabel_VerticalHeightCenter:
      return cb::top_front_center;
    case kAudioChannelLabel_VerticalHeightRight:
      return cb::top_front_right;
    case kAudioChannelLabel_TopBackLeft:
      return cb::top_back_left;
    case kAudioChannelLabel_TopBackCenter:
      return cb::top_back_center;
    case kAudioChannelLabel_TopBackRight:
      return cb::top_back_right;
    default:
      return 0;
  }
}

// 将 CoreAudio AudioChannelLayout 映射回 core::ChannelLayout。
// 注意：CoreAudio 中部分标签存在同值别名（如 ITU_3_2_1 == MPEG_5_1_A、ITU_3_4_1 == MPEG_7_1_C），
// 因此此处使用 if/else if 链避免 switch 重复 case 编译错误。
inline core::ChannelLayout from_apple_channel_layout(const AudioChannelLayout* layout,
                                                     std::uint32_t fallback_channels) noexcept {
  namespace cb = core::channel_bit;
  if (layout == nullptr) {
    return core::ChannelLayout::default_for_channels(fallback_channels);
  }

  const AudioChannelLayoutTag tag = layout->mChannelLayoutTag;
  if (tag == kAudioChannelLayoutTag_UseChannelBitmap) {
    const std::uint64_t mask = static_cast<std::uint64_t>(layout->mChannelBitmap) & kAppleChannelBitmapMask;
    if (mask != 0) {
      return core::ChannelLayout::from_mask(mask);
    }
    return core::ChannelLayout::default_for_channels(fallback_channels);
  }

  if (tag == kAudioChannelLayoutTag_UseChannelDescriptions) {
    const UInt32 count = layout->mNumberChannelDescriptions;
    std::uint64_t mask = 0;
    bool all_mapped = (count > 0);
    for (UInt32 i = 0; i < count; ++i) {
      const std::uint64_t bit = apple_channel_label_to_bit(layout->mChannelDescriptions[i].mChannelLabel);
      if (bit == 0 || (mask & bit) != 0) {
        all_mapped = false;
        break;
      }
      mask |= bit;
    }
    if (all_mapped && mask != 0) {
      return core::ChannelLayout::from_mask(mask);
    }
    return core::ChannelLayout::default_for_channels(count > 0 ? static_cast<std::uint32_t>(count)
                                                               : fallback_channels);
  }

  if ((tag & 0xFFFF0000U) == kAudioChannelLayoutTag_DiscreteInOrder) {
    const std::uint32_t ch = static_cast<std::uint32_t>(tag & 0x0000FFFFU);
    return core::ChannelLayout{ch > 0 ? ch : fallback_channels, 0};
  }

  if ((tag & 0xFFFF0000U) == kAudioChannelLayoutTag_Unknown) {
    const std::uint32_t ch = static_cast<std::uint32_t>(tag & 0x0000FFFFU);
    return core::ChannelLayout::default_for_channels(ch > 0 ? ch : fallback_channels);
  }

  if (tag == kAudioChannelLayoutTag_Mono) {
    return core::ChannelLayout::mono();
  }
  if (tag == kAudioChannelLayoutTag_Stereo || tag == kAudioChannelLayoutTag_StereoHeadphones ||
      tag == kAudioChannelLayoutTag_MatrixStereo || tag == kAudioChannelLayoutTag_MidSide ||
      tag == kAudioChannelLayoutTag_XY || tag == kAudioChannelLayoutTag_Binaural) {
    return core::ChannelLayout::stereo();
  }
  if (tag == kAudioChannelLayoutTag_DVD_4) {
    return core::ChannelLayout::layout_2_1();
  }
  if (tag == kAudioChannelLayoutTag_MPEG_3_0_A || tag == kAudioChannelLayoutTag_MPEG_3_0_B) {
    return core::ChannelLayout::layout_3_0();
  }
  if (tag == kAudioChannelLayoutTag_ITU_2_1) {
    return core::ChannelLayout::from_mask(cb::front_left | cb::front_right | cb::back_center);
  }
  if (tag == kAudioChannelLayoutTag_Quadraphonic || tag == kAudioChannelLayoutTag_ITU_2_2) {
    return core::ChannelLayout::quad();
  }
  if (tag == kAudioChannelLayoutTag_MPEG_4_0_A || tag == kAudioChannelLayoutTag_MPEG_4_0_B) {
    return core::ChannelLayout::surround_4_0();
  }
  if (tag == kAudioChannelLayoutTag_MPEG_5_0_A || tag == kAudioChannelLayoutTag_MPEG_5_0_B ||
      tag == kAudioChannelLayoutTag_MPEG_5_0_C || tag == kAudioChannelLayoutTag_MPEG_5_0_D) {
    return core::ChannelLayout::surround_5_0();
  }
  if (tag == kAudioChannelLayoutTag_MPEG_5_1_A || tag == kAudioChannelLayoutTag_MPEG_5_1_B ||
      tag == kAudioChannelLayoutTag_MPEG_5_1_C || tag == kAudioChannelLayoutTag_MPEG_5_1_D ||
      tag == kAudioChannelLayoutTag_ITU_3_2_1) {
    return core::ChannelLayout::surround_5_1();
  }
  if (tag == kAudioChannelLayoutTag_WAVE_5_1_B) {
    return core::ChannelLayout::surround_5_1_side();
  }
  if (tag == kAudioChannelLayoutTag_MPEG_6_1_A) {
    return core::ChannelLayout::from_mask(cb::front_left | cb::front_right | cb::front_center |
                                          cb::low_frequency | cb::back_left | cb::back_right |
                                          cb::back_center);
  }
  if (tag == kAudioChannelLayoutTag_MPEG_7_1_C) {
    return core::ChannelLayout::surround_7_1();
  }
  if (tag == kAudioChannelLayoutTag_MPEG_7_1_A || tag == kAudioChannelLayoutTag_MPEG_7_1_B) {
    return core::ChannelLayout::from_mask(cb::front_left | cb::front_right | cb::front_center |
                                          cb::low_frequency | cb::back_left | cb::back_right |
                                          cb::front_left_of_center | cb::front_right_of_center);
  }

  const std::uint32_t tag_channels = static_cast<std::uint32_t>(tag & 0x0000FFFFU);
  return core::ChannelLayout::default_for_channels(tag_channels > 0 ? tag_channels
                                                                    : fallback_channels);
}

#endif  // defined(__APPLE__)

}  // namespace yacut::platform::apple
