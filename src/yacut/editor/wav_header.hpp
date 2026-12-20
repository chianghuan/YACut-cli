// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 内部共享的 RIFF/WAV 头构造助手（支持 44B 标准头与 68B WAVE_FORMAT_EXTENSIBLE 扩展头）。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "yacut/core/audio_layout.hpp"

namespace yacut::editor::detail::wav {

struct WavHeaderBuffer {
  std::uint8_t bytes[68]{};
  std::size_t size = 44;
};

inline bool should_use_wav_extensible(std::uint32_t channels, core::ChannelLayout requested_layout,
                                      core::ChannelLayout effective_layout) noexcept {
  if (channels > 2U) {
    return true;
  }
  if (requested_layout.unspecified()) {
    return false;
  }
  return effective_layout.effective_mask() !=
         core::ChannelLayout::default_for_channels(channels).mask;
}

inline WavHeaderBuffer build_wav_header(std::uint32_t sample_rate, std::uint32_t channels,
                                        core::ChannelLayout layout, bool is_f32, bool extensible,
                                        std::uint64_t data_bytes) noexcept {
  WavHeaderBuffer hdr;
  const std::uint16_t bits = is_f32 ? 32U : 16U;
  const std::uint16_t ch_u16 = static_cast<std::uint16_t>(channels);
  const std::uint16_t block_align = static_cast<std::uint16_t>(channels * (bits / 8U));
  const std::uint32_t byte_rate = sample_rate * block_align;

  if (!extensible) {
    hdr.size = 44;
    const auto data_u32 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 36ULL));
    const std::uint32_t riff_size = 36U + data_u32;
    const std::uint32_t fmt_size = 16U;
    const std::uint16_t fmt_tag = is_f32 ? 3U : 1U;  // 3=IEEE_FLOAT, 1=PCM
    std::memcpy(hdr.bytes + 0, "RIFF", 4);
    std::memcpy(hdr.bytes + 4, &riff_size, 4);
    std::memcpy(hdr.bytes + 8, "WAVE", 4);
    std::memcpy(hdr.bytes + 12, "fmt ", 4);
    std::memcpy(hdr.bytes + 16, &fmt_size, 4);
    std::memcpy(hdr.bytes + 20, &fmt_tag, 2);
    std::memcpy(hdr.bytes + 22, &ch_u16, 2);
    std::memcpy(hdr.bytes + 24, &sample_rate, 4);
    std::memcpy(hdr.bytes + 28, &byte_rate, 4);
    std::memcpy(hdr.bytes + 32, &block_align, 2);
    std::memcpy(hdr.bytes + 34, &bits, 2);
    std::memcpy(hdr.bytes + 36, "data", 4);
    std::memcpy(hdr.bytes + 40, &data_u32, 4);
  } else {
    hdr.size = 68;
    const auto data_u32 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 60ULL));
    const std::uint32_t riff_size = 60U + data_u32;
    const std::uint32_t fmt_size = 40U;
    const std::uint16_t fmt_tag = 0xFFFEU;  // WAVE_FORMAT_EXTENSIBLE
    const std::uint16_t cb_size = 22U;
    const std::uint16_t valid_bits = bits;
    const std::uint32_t channel_mask =
        static_cast<std::uint32_t>(layout.effective_mask() & 0xFFFFFFFFULL);
    const std::uint8_t subformat[16] = {
        static_cast<std::uint8_t>(is_f32 ? 0x03U : 0x01U),
        0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    };
    std::memcpy(hdr.bytes + 0, "RIFF", 4);
    std::memcpy(hdr.bytes + 4, &riff_size, 4);
    std::memcpy(hdr.bytes + 8, "WAVE", 4);
    std::memcpy(hdr.bytes + 12, "fmt ", 4);
    std::memcpy(hdr.bytes + 16, &fmt_size, 4);
    std::memcpy(hdr.bytes + 20, &fmt_tag, 2);
    std::memcpy(hdr.bytes + 22, &ch_u16, 2);
    std::memcpy(hdr.bytes + 24, &sample_rate, 4);
    std::memcpy(hdr.bytes + 28, &byte_rate, 4);
    std::memcpy(hdr.bytes + 32, &block_align, 2);
    std::memcpy(hdr.bytes + 34, &bits, 2);
    std::memcpy(hdr.bytes + 36, &cb_size, 2);
    std::memcpy(hdr.bytes + 38, &valid_bits, 2);
    std::memcpy(hdr.bytes + 40, &channel_mask, 4);
    std::memcpy(hdr.bytes + 44, subformat, 16);
    std::memcpy(hdr.bytes + 60, "data", 4);
    std::memcpy(hdr.bytes + 64, &data_u32, 4);
  }
  return hdr;
}

}  // namespace yacut::editor::detail::wav
