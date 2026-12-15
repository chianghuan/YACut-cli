// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 音频声道布局契约：采用 SMPTE / WAVEFORMATEXTENSIBLE / FFmpeg 原生扬声器位掩码。
//
// 约束：
// - 纯头文件，不依赖任何平台 SDK 或 libav 头文件；
// - 声道顺序严格按位掩码由低位到高位排列；
// - mask == 0 表示未显式指定扬声器位置，由 effective_mask() 按声道数回落至标准默认布局。

#include <bit>
#include <cstdint>
#include <string_view>

namespace yacut::core {

// 标准 SMPTE / WAVE / FFmpeg 原生扬声器位掩码常量。
namespace channel_bit {

inline constexpr std::uint64_t front_left = 1ULL << 0;
inline constexpr std::uint64_t front_right = 1ULL << 1;
inline constexpr std::uint64_t front_center = 1ULL << 2;
inline constexpr std::uint64_t low_frequency = 1ULL << 3;
inline constexpr std::uint64_t back_left = 1ULL << 4;
inline constexpr std::uint64_t back_right = 1ULL << 5;
inline constexpr std::uint64_t front_left_of_center = 1ULL << 6;
inline constexpr std::uint64_t front_right_of_center = 1ULL << 7;
inline constexpr std::uint64_t back_center = 1ULL << 8;
inline constexpr std::uint64_t side_left = 1ULL << 9;
inline constexpr std::uint64_t side_right = 1ULL << 10;
inline constexpr std::uint64_t top_center = 1ULL << 11;
inline constexpr std::uint64_t top_front_left = 1ULL << 12;
inline constexpr std::uint64_t top_front_center = 1ULL << 13;
inline constexpr std::uint64_t top_front_right = 1ULL << 14;
inline constexpr std::uint64_t top_back_left = 1ULL << 15;
inline constexpr std::uint64_t top_back_center = 1ULL << 16;
inline constexpr std::uint64_t top_back_right = 1ULL << 17;

}  // namespace channel_bit

struct ChannelLayout {
  std::uint32_t channels = 0;
  std::uint64_t mask = 0;  // 0 means unspecified; use default_for_channels(channels)

  static constexpr ChannelLayout mono() noexcept {
    return ChannelLayout{1, channel_bit::front_center};
  }

  static constexpr ChannelLayout stereo() noexcept {
    return ChannelLayout{2, channel_bit::front_left | channel_bit::front_right};
  }

  static constexpr ChannelLayout layout_2_1() noexcept {
    return ChannelLayout{
        3, channel_bit::front_left | channel_bit::front_right | channel_bit::low_frequency};
  }

  static constexpr ChannelLayout layout_3_0() noexcept {
    return ChannelLayout{
        3, channel_bit::front_left | channel_bit::front_right | channel_bit::front_center};
  }

  static constexpr ChannelLayout quad() noexcept {
    return ChannelLayout{4, channel_bit::front_left | channel_bit::front_right |
                                channel_bit::back_left | channel_bit::back_right};
  }

  static constexpr ChannelLayout surround_4_0() noexcept {
    return ChannelLayout{4, channel_bit::front_left | channel_bit::front_right |
                                channel_bit::front_center | channel_bit::back_center};
  }

  static constexpr ChannelLayout surround_5_0() noexcept {
    return ChannelLayout{5, channel_bit::front_left | channel_bit::front_right |
                                channel_bit::front_center | channel_bit::back_left |
                                channel_bit::back_right};
  }

  static constexpr ChannelLayout surround_5_1() noexcept {
    return ChannelLayout{6, channel_bit::front_left | channel_bit::front_right |
                                channel_bit::front_center | channel_bit::low_frequency |
                                channel_bit::back_left | channel_bit::back_right};
  }

  static constexpr ChannelLayout surround_5_1_side() noexcept {
    return ChannelLayout{6, channel_bit::front_left | channel_bit::front_right |
                                channel_bit::front_center | channel_bit::low_frequency |
                                channel_bit::side_left | channel_bit::side_right};
  }

  static constexpr ChannelLayout surround_7_1() noexcept {
    return ChannelLayout{8, channel_bit::front_left | channel_bit::front_right |
                                channel_bit::front_center | channel_bit::low_frequency |
                                channel_bit::back_left | channel_bit::back_right |
                                channel_bit::side_left | channel_bit::side_right};
  }

  static constexpr ChannelLayout from_mask(std::uint64_t m) noexcept {
    return ChannelLayout{static_cast<std::uint32_t>(std::popcount(m)), m};
  }

  static constexpr ChannelLayout default_for_channels(std::uint32_t n) noexcept {
    switch (n) {
      case 0:
        return ChannelLayout{0, 0};
      case 1:
        return mono();
      case 2:
        return stereo();
      case 3:
        return layout_2_1();
      case 4:
        return quad();
      case 5:
        return surround_5_0();
      case 6:
        return surround_5_1();
      case 7:
        return ChannelLayout{7, channel_bit::front_left | channel_bit::front_right |
                                    channel_bit::front_center | channel_bit::low_frequency |
                                    channel_bit::back_center | channel_bit::side_left |
                                    channel_bit::side_right};
      case 8:
        return surround_7_1();
      default:
        return ChannelLayout{n, 0};
    }
  }

  constexpr bool valid() const noexcept {
    return channels > 0 &&
           (mask == 0 || static_cast<std::uint32_t>(std::popcount(mask)) == channels);
  }

  constexpr bool unspecified() const noexcept { return channels == 0 && mask == 0; }

  constexpr std::uint64_t effective_mask() const noexcept {
    return mask != 0 ? mask : default_for_channels(channels).mask;
  }

  constexpr std::string_view name() const noexcept {
    if (channels == 0) {
      return "unspecified";
    }
    if (!valid()) {
      return "custom";
    }
    const std::uint64_t m = effective_mask();
    if (m == 0) {
      return "unspecified";
    }
    if (channels == 1 && m == mono().mask) return "mono";
    if (channels == 2 && m == stereo().mask) return "stereo";
    if (channels == 3 && m == layout_2_1().mask) return "2.1";
    if (channels == 3 && m == layout_3_0().mask) return "3.0";
    if (channels == 4 && m == quad().mask) return "quad";
    if (channels == 4 && m == surround_4_0().mask) return "4.0";
    if (channels == 5 && m == surround_5_0().mask) return "5.0";
    if (channels == 6 && m == surround_5_1().mask) return "5.1";
    if (channels == 6 && m == surround_5_1_side().mask) return "5.1(side)";
    if (channels == 8 && m == surround_7_1().mask) return "7.1";
    return "custom";
  }

  friend constexpr bool operator==(const ChannelLayout&, const ChannelLayout&) noexcept = default;
};

}  // namespace yacut::core
