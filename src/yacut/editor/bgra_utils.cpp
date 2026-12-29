// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/bgra_utils.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "yacut/ffmpeg/soft_image_encoder.hpp"

namespace yacut::editor::detail {

std::uint32_t align_even_min2(std::uint32_t value) noexcept {
  if (value <= 2U) {
    return 2U;
  }
  return value & ~1U;
}

std::uint32_t round_to_even_min2(double value) noexcept {
  if (!(value >= 2.0)) {
    return 2U;
  }
  const auto rounded = static_cast<std::uint64_t>(std::llround(value / 2.0)) * 2ULL;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(2ULL, rounded));
}

void resample_bgra_frame(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                         std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h,
                         core::FillMode fill_mode) noexcept {
  const core::PresentMapping m = core::compute_present_mapping(src_w, src_h, dst_w, dst_h, fill_mode);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst);
  if (m.dst.x > 0 || m.dst.y > 0 || m.dst.width < dst_w || m.dst.height < dst_h) {
    std::fill_n(dst_u32, static_cast<std::size_t>(dst_w) * dst_h, 0xFF000000U);
  }
  if (m.src.width == 0 || m.src.height == 0 || m.dst.width == 0 || m.dst.height == 0) {
    return;
  }

  // Fast path: 1:1 copy without scaling.
  if (m.src.width == m.dst.width && m.src.height == m.dst.height) {
    const std::size_t row_bytes = static_cast<std::size_t>(m.dst.width) * 4U;
    for (std::uint32_t dy = 0; dy < m.dst.height; ++dy) {
      const std::uint8_t* srow =
          src + (static_cast<std::size_t>(m.src.y + dy) * src_w + m.src.x) * 4U;
      std::uint8_t* drow =
          dst + (static_cast<std::size_t>(m.dst.y + dy) * dst_w + m.dst.x) * 4U;
      std::memcpy(drow, srow, row_bytes);
    }
    return;
  }

  const float scale_x = static_cast<float>(m.src.width) / static_cast<float>(m.dst.width);
  const float scale_y = static_cast<float>(m.src.height) / static_cast<float>(m.dst.height);
  const float src_x0 = static_cast<float>(m.src.x);
  const float src_y0 = static_cast<float>(m.src.y);
  const float max_x = static_cast<float>(src_w - 1U);
  const float max_y = static_cast<float>(src_h - 1U);

  // Precompute horizontal source offsets & fixed-point weights once per frame (O(dst_w) instead of O(dst_w * dst_h)).
  struct XSample {
    std::uint32_t off0;
    std::uint32_t off1;
    std::uint16_t wx0;
    std::uint16_t wx1;
  };
  std::vector<XSample> x_lut(m.dst.width);
  for (std::uint32_t dx = 0; dx < m.dst.width; ++dx) {
    const float sx = std::clamp(src_x0 + (static_cast<float>(dx) + 0.5F) * scale_x - 0.5F,
                                0.0F, max_x);
    const auto x0 = static_cast<std::uint32_t>(sx);
    const std::uint32_t x1 = (x0 + 1U < src_w) ? (x0 + 1U) : (src_w - 1U);
    const auto wx1 = static_cast<std::uint16_t>(std::lround((sx - static_cast<float>(x0)) * 256.0F));
    x_lut[dx] = XSample{x0 * 4U, x1 * 4U, static_cast<std::uint16_t>(256U - wx1), wx1};
  }

  const XSample* const lut_ptr = x_lut.data();
  const std::uint32_t w = m.dst.width;
  for (std::uint32_t dy = 0; dy < m.dst.height; ++dy) {
    const float sy = std::clamp(src_y0 + (static_cast<float>(dy) + 0.5F) * scale_y - 0.5F,
                                0.0F, max_y);
    const auto y0 = static_cast<std::uint32_t>(sy);
    const std::uint32_t y1 = (y0 + 1U < src_h) ? (y0 + 1U) : (src_h - 1U);
    const auto wy1 = static_cast<std::uint32_t>(std::lround((sy - static_cast<float>(y0)) * 256.0F));
    const std::uint32_t wy0 = 256U - wy1;

    const std::uint8_t* const row0 = src + static_cast<std::size_t>(y0) * src_w * 4U;
    const std::uint8_t* const row1 = src + static_cast<std::size_t>(y1) * src_w * 4U;
    std::uint8_t* out = dst + (static_cast<std::size_t>(m.dst.y + dy) * dst_w + m.dst.x) * 4U;

    for (std::uint32_t dx = 0; dx < w; ++dx) {
      const XSample& xs = lut_ptr[dx];
      const std::uint8_t* const p00 = row0 + xs.off0;
      const std::uint8_t* const p01 = row0 + xs.off1;
      const std::uint8_t* const p10 = row1 + xs.off0;
      const std::uint8_t* const p11 = row1 + xs.off1;
      const std::uint32_t wx0 = xs.wx0;
      const std::uint32_t wx1 = xs.wx1;

      out[0] = static_cast<std::uint8_t>(
          (((p00[0] * wx0 + p01[0] * wx1) * wy0 + (p10[0] * wx0 + p11[0] * wx1) * wy1) + 32768U) >> 16);
      out[1] = static_cast<std::uint8_t>(
          (((p00[1] * wx0 + p01[1] * wx1) * wy0 + (p10[1] * wx0 + p11[1] * wx1) * wy1) + 32768U) >> 16);
      out[2] = static_cast<std::uint8_t>(
          (((p00[2] * wx0 + p01[2] * wx1) * wy0 + (p10[2] * wx0 + p11[2] * wx1) * wy1) + 32768U) >> 16);
      out[3] = static_cast<std::uint8_t>(
          (((p00[3] * wx0 + p01[3] * wx1) * wy0 + (p10[3] * wx0 + p11[3] * wx1) * wy1) + 32768U) >> 16);
      out += 4;
    }
  }
}

std::string image_format_extension(hal::ImageEncodeFormat fmt) {
  switch (fmt) {
    case hal::ImageEncodeFormat::png:
      return ".png";
    case hal::ImageEncodeFormat::jpeg:
      return ".jpg";
    case hal::ImageEncodeFormat::bmp:
      return ".bmp";
    case hal::ImageEncodeFormat::yuv420p:
      return ".yuv";
    case hal::ImageEncodeFormat::webp:
      return ".webp";
  }
  return ".png";
}

std::vector<std::unique_ptr<hal::IImageEncoder>> create_image_encoders(
    const core::BackendRegistry* registry, std::string_view preferred) {
  std::vector<std::unique_ptr<hal::IImageEncoder>> encoders;
  auto try_add = [&](std::string_view name) {
    if (registry == nullptr || name.empty()) {
      return;
    }
    core::Expected<std::unique_ptr<core::Backend>> created =
        registry->create(core::BackendKind::image_encoder, name);
    if (!created || !created.value()) {
      return;
    }
    if (dynamic_cast<hal::IImageEncoder*>(created.value().get()) == nullptr) {
      return;
    }
    encoders.emplace_back(static_cast<hal::IImageEncoder*>(created.value().release()));
  };

  if (!preferred.empty()) {
    try_add(preferred);
  }
  if (registry != nullptr) {
    for (const core::BackendInfo& info : registry->available(core::BackendKind::image_encoder)) {
      if (info.name == preferred) {
        continue;
      }
      try_add(info.name);
    }
  }
  encoders.push_back(std::make_unique<ffmpeg::FFmpegSoftImageEncoder>());
  return encoders;
}

core::Status encode_image_to_file(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
    const hal::ImageInput& input, std::string_view output_path,
    const hal::ImageEncodeOptions& options) {
  core::Status last_error = core::ErrorCode::unsupported_format;
  for (const auto& enc : encoders) {
    if (!enc) {
      continue;
    }
    const core::Status st = enc->encode_to_file(input, output_path, options);
    if (st.ok()) {
      return {};
    }
    last_error = st;
    if (st.error() != core::ErrorCode::unsupported_format) {
      return st;
    }
  }
  return last_error;
}

namespace {

// 极简 5×7 点阵字模（0-9、':'、'.'），用于网格拼图左上角时间码，零字体库依赖。
const std::array<std::uint8_t, 7>* glyph_5x7(char ch) noexcept {
  static constexpr std::array<std::array<std::uint8_t, 7>, 12> kGlyphs = {{
      {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // 0
      {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
      {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F},  // 2
      {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E},  // 3
      {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // 4
      {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // 5
      {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // 6
      {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
      {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // 8
      {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // 9
      {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},  // :
      {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},  // .
  }};
  if (ch >= '0' && ch <= '9') return &kGlyphs[static_cast<std::size_t>(ch - '0')];
  if (ch == ':') return &kGlyphs[10];
  if (ch == '.') return &kGlyphs[11];
  return nullptr;
}

}  // namespace

std::vector<GrabTimestampGroup> build_grab_timestamp_groups(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::chrono::nanoseconds duration) {
  std::vector<std::pair<std::chrono::nanoseconds, std::size_t>> entries;
  entries.reserve(timestamps.size());
  const bool has_duration = duration > std::chrono::nanoseconds::zero();
  const std::chrono::nanoseconds max_valid =
      has_duration ? (duration - std::chrono::nanoseconds{1}) : std::chrono::nanoseconds::zero();

  for (std::size_t i = 0; i < timestamps.size(); ++i) {
    std::chrono::nanoseconds clamped =
        timestamps[i] < std::chrono::nanoseconds::zero() ? std::chrono::nanoseconds::zero()
                                                         : timestamps[i];
    if (has_duration && clamped >= duration) {
      clamped = max_valid;
    }
    entries.emplace_back(clamped, i);
  }

  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    return a.second < b.second;
  });

  std::vector<GrabTimestampGroup> groups;
  groups.reserve(entries.size());
  for (const auto& [clamped, idx] : entries) {
    if (!groups.empty() && groups.back().effective_pts == clamped) {
      groups.back().requests.push_back(GrabRequestSlot{idx, timestamps[idx]});
    } else {
      GrabTimestampGroup g;
      g.effective_pts = clamped;
      g.requests.push_back(GrabRequestSlot{idx, timestamps[idx]});
      groups.push_back(std::move(g));
    }
  }
  return groups;
}

std::string format_short_timecode(std::chrono::nanoseconds ts) {
  const auto total_ms = std::max<std::int64_t>(
      0, std::chrono::duration_cast<std::chrono::milliseconds>(ts).count());
  const std::int64_t minutes = total_ms / 60'000;
  const std::int64_t seconds = (total_ms / 1'000) % 60;
  const std::int64_t tenths = (total_ms % 1'000) / 100;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02lld:%02lld.%lld", static_cast<long long>(minutes),
                static_cast<long long>(seconds), static_cast<long long>(tenths));
  return std::string(buf);
}

void draw_timecode_badge(std::uint8_t* canvas, std::uint32_t canvas_w, std::uint32_t canvas_h,
                         std::uint32_t origin_x, std::uint32_t origin_y, std::uint32_t max_w,
                         std::uint32_t max_h, std::string_view text) noexcept {
  constexpr std::uint32_t kScale = 2U;
  constexpr std::uint32_t kCharW = 6U * kScale;
  constexpr std::uint32_t kCharH = 7U * kScale;
  constexpr std::uint32_t kPad = 4U;

  const std::uint32_t box_w =
      std::min(max_w, static_cast<std::uint32_t>(text.size()) * kCharW + kPad * 2U);
  const std::uint32_t box_h = std::min(max_h, kCharH + kPad * 2U);
  // 半透明黑底条
  for (std::uint32_t y = 0; y < box_h && origin_y + y < canvas_h; ++y) {
    std::uint8_t* row =
        canvas + (static_cast<std::size_t>(origin_y + y) * canvas_w + origin_x) * 4U;
    for (std::uint32_t x = 0; x < box_w && origin_x + x < canvas_w; ++x) {
      std::uint8_t* px = row + static_cast<std::size_t>(x) * 4U;
      px[0] = static_cast<std::uint8_t>((px[0] * 80U) / 255U);
      px[1] = static_cast<std::uint8_t>((px[1] * 80U) / 255U);
      px[2] = static_cast<std::uint8_t>((px[2] * 80U) / 255U);
      px[3] = 255U;
    }
  }
  // 白色点阵字符
  for (std::size_t idx = 0; idx < text.size(); ++idx) {
    const auto* bits = glyph_5x7(text[idx]);
    if (bits == nullptr) {
      continue;
    }
    const std::uint32_t gx = origin_x + kPad + static_cast<std::uint32_t>(idx) * kCharW;
    const std::uint32_t gy = origin_y + kPad;
    for (std::uint32_t r = 0; r < 7U; ++r) {
      const std::uint8_t row_bits = (*bits)[r];
      for (std::uint32_t c = 0; c < 5U; ++c) {
        if ((row_bits & (1U << (4U - c))) == 0U) {
          continue;
        }
        for (std::uint32_t sy = 0; sy < kScale; ++sy) {
          const std::uint32_t py = gy + r * kScale + sy;
          if (py >= canvas_h || py >= origin_y + box_h) continue;
          for (std::uint32_t sx = 0; sx < kScale; ++sx) {
            const std::uint32_t px_x = gx + c * kScale + sx;
            if (px_x >= canvas_w || px_x >= origin_x + box_w) continue;
            std::uint8_t* px =
                canvas + (static_cast<std::size_t>(py) * canvas_w + px_x) * 4U;
            px[0] = 255U;
            px[1] = 255U;
            px[2] = 255U;
            px[3] = 255U;
          }
        }
      }
    }
  }
}

}  // namespace yacut::editor::detail
