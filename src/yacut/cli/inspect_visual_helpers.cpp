// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "inspect_visual_helpers.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"

namespace yacut::cli {
namespace {

constexpr std::int64_t kMaxInspectTimestampMs =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::nanoseconds::max()).count();

std::optional<double> parse_finite_double(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  double val = 0.0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val);
  if (ec != std::errc{} || ptr != end || !std::isfinite(val)) {
    return std::nullopt;
  }
  return val;
}

std::vector<std::string_view> split_char(std::string_view text, char delim) {
  std::vector<std::string_view> parts;
  std::size_t pos = 0;
  while (true) {
    const std::size_t next = text.find(delim, pos);
    if (next == std::string_view::npos) {
      parts.push_back(text.substr(pos));
      break;
    }
    parts.push_back(text.substr(pos, next - pos));
    pos = next + 1U;
  }
  return parts;
}

struct BgraColor {
  std::uint8_t b = 255;
  std::uint8_t g = 255;
  std::uint8_t r = 255;
  std::uint8_t a = 255;
};

constexpr std::array<BgraColor, 6> kLayerPalette{{
    {255, 224, 0, 255},    // Electric cyan
    {220, 64, 255, 255},   // Vivid magenta
    {80, 240, 120, 255},   // Mint lime
    {40, 196, 255, 255},   // Warm amber
    {255, 160, 80, 255},   // Sky blue
    {110, 110, 255, 255},  // Coral red
}};

void blend_pixel(std::uint8_t* pixels, std::uint32_t w, std::uint32_t h, std::uint32_t stride,
                 int x, int y, BgraColor c, float alpha_scale = 1.0F) noexcept {
  if (x < 0 || y < 0 || x >= static_cast<int>(w) || y >= static_cast<int>(h)) {
    return;
  }
  const float a =
      std::clamp((static_cast<float>(c.a) / 255.0F) * alpha_scale, 0.0F, 1.0F);
  if (a <= 0.0F) {
    return;
  }
  std::uint8_t* dst =
      pixels + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 4U;
  const float inv = 1.0F - a;
  dst[0] = static_cast<std::uint8_t>(std::lround(dst[0] * inv + c.b * a));
  dst[1] = static_cast<std::uint8_t>(std::lround(dst[1] * inv + c.g * a));
  dst[2] = static_cast<std::uint8_t>(std::lround(dst[2] * inv + c.r * a));
  dst[3] = static_cast<std::uint8_t>(
      std::min<long>(255L, std::lround(dst[3] + (255.0F - dst[3]) * a)));
}

void fill_rect(std::uint8_t* pixels, std::uint32_t w, std::uint32_t h, std::uint32_t stride,
               int x0, int y0, int rw, int rh, BgraColor c) noexcept {
  const int x_start = std::max(0, x0);
  const int y_start = std::max(0, y0);
  const int x_end = std::min(static_cast<int>(w), x0 + rw);
  const int y_end = std::min(static_cast<int>(h), y0 + rh);
  for (int y = y_start; y < y_end; ++y) {
    for (int x = x_start; x < x_end; ++x) {
      blend_pixel(pixels, w, h, stride, x, y, c);
    }
  }
}

void draw_thick_line(std::uint8_t* pixels, std::uint32_t w, std::uint32_t h, std::uint32_t stride,
                     double x0, double y0, double x1, double y1, double radius,
                     BgraColor c) noexcept {
  const double dx = x1 - x0;
  const double dy = y1 - y0;
  const double len_sq = dx * dx + dy * dy;
  const int min_x = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - radius - 1.5)));
  const int max_x =
      std::min(static_cast<int>(w) - 1, static_cast<int>(std::ceil(std::max(x0, x1) + radius + 1.5)));
  const int min_y = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - radius - 1.5)));
  const int max_y =
      std::min(static_cast<int>(h) - 1, static_cast<int>(std::ceil(std::max(y0, y1) + radius + 1.5)));
  if (min_x > max_x || min_y > max_y) {
    return;
  }
  for (int y = min_y; y <= max_y; ++y) {
    const double py = static_cast<double>(y) + 0.5;
    for (int x = min_x; x <= max_x; ++x) {
      const double px = static_cast<double>(x) + 0.5;
      double t = 0.0;
      if (len_sq > 1e-6) {
        t = std::clamp(((px - x0) * dx + (py - y0) * dy) / len_sq, 0.0, 1.0);
      }
      const double cx = x0 + t * dx;
      const double cy = y0 + t * dy;
      const double dist = std::hypot(px - cx, py - cy);
      if (dist <= radius + 0.75) {
        const float cov =
            dist <= radius - 0.5 ? 1.0F : static_cast<float>(std::clamp(radius + 0.5 - dist, 0.0, 1.0));
        if (cov > 0.0F) {
          blend_pixel(pixels, w, h, stride, x, y, c, cov);
        }
      }
    }
  }
}

// Compact 5x7 uppercase/ASCII bitmap glyphs for crisp dependency-free clip_id labels.
std::array<std::uint8_t, 7> glyph_5x7(char ch) noexcept {
  if (ch >= 'a' && ch <= 'z') {
    ch = static_cast<char>(ch - 'a' + 'A');
  }
  switch (ch) {
    case '0': return {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E};
    case '1': return {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E};
    case '2': return {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F};
    case '3': return {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E};
    case '4': return {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02};
    case '5': return {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E};
    case '6': return {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E};
    case '7': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08};
    case '8': return {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E};
    case '9': return {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C};
    case 'A': return {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11};
    case 'B': return {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E};
    case 'C': return {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E};
    case 'D': return {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C};
    case 'E': return {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F};
    case 'F': return {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10};
    case 'G': return {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F};
    case 'H': return {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11};
    case 'I': return {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E};
    case 'J': return {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C};
    case 'K': return {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11};
    case 'L': return {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F};
    case 'M': return {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11};
    case 'N': return {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11};
    case 'O': return {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E};
    case 'P': return {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10};
    case 'Q': return {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D};
    case 'R': return {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11};
    case 'S': return {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E};
    case 'T': return {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
    case 'U': return {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E};
    case 'V': return {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04};
    case 'W': return {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11};
    case 'X': return {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11};
    case 'Y': return {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04};
    case 'Z': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F};
    case '_': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};
    case '-': return {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    case '.': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
    case ':': return {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00};
    case '/': return {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
    case '#': return {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A};
    case '%': return {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13};
    case '(': return {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02};
    case ')': return {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08};
    case ' ': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    default:  return {0x0E, 0x11, 0x02, 0x04, 0x04, 0x00, 0x04};  // '?'
  }
}

void draw_label_badge(std::uint8_t* pixels, std::uint32_t w, std::uint32_t h, std::uint32_t stride,
                      int anchor_x, int anchor_y, std::string_view label,
                      BgraColor accent) noexcept {
  if (label.empty() || w == 0 || h == 0) {
    return;
  }
  const int scale = (w >= 960U) ? 2 : 1;
  const int char_w = 5 * scale;
  const int char_h = 7 * scale;
  const int gap = scale;
  const int pad_x = 5 * scale;
  const int pad_y = 3 * scale;
  const int accent_w = 3 * scale;
  const std::size_t max_chars = 28U;
  const std::string_view text = label.substr(0, std::min(label.size(), max_chars));
  const int text_w = static_cast<int>(text.size()) * (char_w + gap) - gap;
  const int box_w = accent_w + pad_x * 2 + text_w;
  const int box_h = pad_y * 2 + char_h;

  int bx = std::clamp(anchor_x, 2, std::max(2, static_cast<int>(w) - box_w - 2));
  int by = std::clamp(anchor_y, 2, std::max(2, static_cast<int>(h) - box_h - 2));

  // Dark semi-transparent badge + colored left accent bar.
  fill_rect(pixels, w, h, stride, bx, by, box_w, box_h, BgraColor{18, 18, 22, 212});
  fill_rect(pixels, w, h, stride, bx, by, accent_w, box_h, accent);

  int pen_x = bx + accent_w + pad_x;
  const int pen_y = by + pad_y;
  const BgraColor fg{250, 250, 250, 255};
  for (char ch : text) {
    const auto rows = glyph_5x7(ch);
    for (int r = 0; r < 7; ++r) {
      const std::uint8_t bits = rows[static_cast<std::size_t>(r)];
      for (int c = 0; c < 5; ++c) {
        if ((bits & (1U << (4 - c))) != 0U) {
          fill_rect(pixels, w, h, stride, pen_x + c * scale, pen_y + r * scale, scale, scale, fg);
        }
      }
    }
    pen_x += char_w + gap;
  }
}

}  // namespace

std::optional<std::vector<std::int64_t>> parse_timestamp_list(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  const auto parts = split_char(text, ',');
  std::vector<std::int64_t> result;
  result.reserve(parts.size());
  for (std::string_view part : parts) {
    const auto val = parse_integer<std::int64_t>(part);
    if (!val.has_value() || *val < 0 || *val > kMaxInspectTimestampMs) {
      return std::nullopt;
    }
    result.push_back(*val);
  }
  if (result.empty()) {
    return std::nullopt;
  }
  return result;
}

std::optional<NormalizedCrop> parse_crop_rect(std::string_view text) {
  const auto parts = split_char(text, ',');
  if (parts.size() != 4U) {
    return std::nullopt;
  }
  const auto x = parse_finite_double(parts[0]);
  const auto y = parse_finite_double(parts[1]);
  const auto w = parse_finite_double(parts[2]);
  const auto h = parse_finite_double(parts[3]);
  if (!x || !y || !w || !h) {
    return std::nullopt;
  }
  if (*x < 0.0 || *x >= 1.0 || *y < 0.0 || *y >= 1.0) {
    return std::nullopt;
  }
  if (*w <= 0.0 || *h <= 0.0) {
    return std::nullopt;
  }
  if (*x + *w > 1.0001 || *y + *h > 1.0001) {
    return std::nullopt;
  }
  return NormalizedCrop{*x, *y, *w, *h};
}

std::optional<OnionSpec> parse_onion_spec(std::string_view text) {
  const auto parts = split_char(text, ':');
  if (parts.size() != 3U) {
    return std::nullopt;
  }
  const auto start_ms = parse_integer<std::int64_t>(parts[0]);
  const auto end_ms = parse_integer<std::int64_t>(parts[1]);
  const auto count = parse_integer<std::uint32_t>(parts[2]);
  if (!start_ms || !end_ms || !count) {
    return std::nullopt;
  }
  if (*start_ms < 0 || *end_ms <= *start_ms || *end_ms > kMaxInspectTimestampMs) {
    return std::nullopt;
  }
  if (*count < 2U || *count > 32U) {
    return std::nullopt;
  }
  return OnionSpec{*start_ms, *end_ms, *count};
}

std::vector<std::chrono::nanoseconds> build_onion_timestamps(const OnionSpec& spec) {
  std::vector<std::chrono::nanoseconds> ts;
  ts.reserve(spec.count);
  const double span_ms = static_cast<double>(spec.end_ms - spec.start_ms);
  const double denom = static_cast<double>(spec.count - 1U);
  for (std::uint32_t i = 0; i < spec.count; ++i) {
    const auto offset_ms = static_cast<std::int64_t>(std::llround(span_ms * (i / denom)));
    ts.push_back(std::chrono::milliseconds(spec.start_ms + offset_ms));
  }
  return ts;
}

editor::GrabbedFrame crop_bgra_frame(const editor::GrabbedFrame& src, const NormalizedCrop& crop) {
  if (src.width == 0 || src.height == 0 || src.pixels.empty()) {
    return src;
  }
  const std::int64_t W = static_cast<std::int64_t>(src.width);
  const std::int64_t H = static_cast<std::int64_t>(src.height);
  const std::int64_t px = std::clamp<std::int64_t>(std::llround(crop.x * W), 0, W - 1);
  const std::int64_t py = std::clamp<std::int64_t>(std::llround(crop.y * H), 0, H - 1);
  const std::int64_t pw = std::clamp<std::int64_t>(std::llround(crop.w * W), 1, W - px);
  const std::int64_t ph = std::clamp<std::int64_t>(std::llround(crop.h * H), 1, H - py);

  editor::GrabbedFrame out;
  out.width = static_cast<std::uint32_t>(pw);
  out.height = static_cast<std::uint32_t>(ph);
  out.stride = out.width * 4U;
  out.format = src.format;
  out.expect_pts = src.expect_pts;
  out.actual_pts = src.actual_pts;
  out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height, 0U);

  for (std::uint32_t y = 0; y < out.height; ++y) {
    const std::uint8_t* src_row = src.pixels.data() +
                                  static_cast<std::size_t>(py + y) * src.stride +
                                  static_cast<std::size_t>(px) * 4U;
    std::uint8_t* dst_row = out.pixels.data() + static_cast<std::size_t>(y) * out.stride;
    std::memcpy(dst_row, src_row, out.stride);
  }
  return out;
}

editor::GrabbedFrame blend_onion_frames(const std::vector<editor::GrabbedFrame>& frames) {
  if (frames.empty()) {
    return {};
  }
  if (frames.size() == 1U) {
    return frames.front();
  }
  const std::uint32_t w = frames.front().width;
  const std::uint32_t h = frames.front().height;
  const std::uint32_t stride = w * 4U;
  const std::size_t pixel_count = static_cast<std::size_t>(w) * h;

  // Normalized progressive weights w_i ~ (i + 1)^1.5 so earliest frame is a faint ghost,
  // latest frame is strongest, and static backgrounds sum to exactly 1.0 (zero washout).
  std::vector<double> weights(frames.size(), 0.0);
  double w_sum = 0.0;
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const double raw = std::pow(static_cast<double>(i + 1U), 1.5);
    weights[i] = raw;
    w_sum += raw;
  }
  for (double& wt : weights) {
    wt /= w_sum;
  }

  std::vector<double> accum(pixel_count * 4U, 0.0);
  for (std::size_t f = 0; f < frames.size(); ++f) {
    const editor::GrabbedFrame& fr = frames[f];
    if (fr.width != w || fr.height != h) {
      continue;
    }
    const double wt = weights[f];
    for (std::uint32_t y = 0; y < h; ++y) {
      const std::uint8_t* row = fr.pixels.data() + static_cast<std::size_t>(y) * fr.stride;
      double* dst = accum.data() + static_cast<std::size_t>(y) * w * 4U;
      for (std::uint32_t x = 0; x < w; ++x) {
        const std::size_t off = static_cast<std::size_t>(x) * 4U;
        dst[off + 0U] += static_cast<double>(row[off + 0U]) * wt;
        dst[off + 1U] += static_cast<double>(row[off + 1U]) * wt;
        dst[off + 2U] += static_cast<double>(row[off + 2U]) * wt;
        dst[off + 3U] += static_cast<double>(row[off + 3U]) * wt;
      }
    }
  }

  editor::GrabbedFrame out;
  out.width = w;
  out.height = h;
  out.stride = stride;
  out.format = hal::PixelFormat::bgra8;
  out.expect_pts = frames.back().expect_pts;
  out.actual_pts = frames.back().actual_pts;
  out.pixels.resize(pixel_count * 4U, 0U);
  for (std::size_t i = 0; i < pixel_count * 4U; ++i) {
    out.pixels[i] = static_cast<std::uint8_t>(std::clamp(std::lround(accum[i]), 0L, 255L));
  }
  return out;
}

void draw_bounds_overlay_bgra(editor::GrabbedFrame& frame,
                              const std::vector<editor::ClipBounds>& layers) {
  if (frame.width == 0 || frame.height == 0 || frame.pixels.empty() || layers.empty()) {
    return;
  }
  const double stroke_r = (frame.width >= 960U) ? 1.5 : 1.0;
  const int corner_half = (frame.width >= 960U) ? 4 : 3;

  // Draw bottom-to-top so higher-layer labels & borders sit cleanly on top.
  for (std::size_t idx = layers.size(); idx > 0U; --idx) {
    const editor::ClipBounds& cb = layers[idx - 1U];
    if (cb.bounds.clipped_empty) {
      continue;
    }
    const BgraColor color = kLayerPalette[cb.layer % kLayerPalette.size()];
    const BgraColor shadow{0, 0, 0, 175};
    const auto& c = cb.bounds.corners;

    // 1) Dark outer halo + vivid OBB edges (inset slightly if edge sits right on canvas border).
    auto clamp_pt = [&](core::Vec2 p) -> core::Vec2 {
      return {
          std::clamp(p.x, 1.5, static_cast<double>(frame.width) - 1.5),
          std::clamp(p.y, 1.5, static_cast<double>(frame.height) - 1.5),
      };
    };
    std::array<core::Vec2, 4> pts{clamp_pt(c[0]), clamp_pt(c[1]), clamp_pt(c[2]), clamp_pt(c[3])};
    for (std::size_t e = 0; e < 4U; ++e) {
      const core::Vec2 a = pts[e];
      const core::Vec2 b = pts[(e + 1U) % 4U];
      draw_thick_line(frame.pixels.data(), frame.width, frame.height, frame.stride, a.x, a.y, b.x,
                      b.y, stroke_r + 1.0, shadow);
      draw_thick_line(frame.pixels.data(), frame.width, frame.height, frame.stride, a.x, a.y, b.x,
                      b.y, stroke_r, color);
    }

    // 2) Corner squares.
    for (const core::Vec2& p : pts) {
      const int cx = static_cast<int>(std::lround(p.x));
      const int cy = static_cast<int>(std::lround(p.y));
      fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, cx - corner_half - 1,
                cy - corner_half - 1, (corner_half + 1) * 2 + 1, (corner_half + 1) * 2 + 1, shadow);
      fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, cx - corner_half,
                cy - corner_half, corner_half * 2 + 1, corner_half * 2 + 1, color);
    }

    // 3) Readable label badge near top-left corner (offset downward slightly by layer index
    //    when multiple full-canvas layers share (0, 0) so badges never completely overlap).
    const bool near_origin = (cb.bounds.min_x < 12.0 && cb.bounds.min_y < 12.0);
    const int label_x = static_cast<int>(std::lround(cb.bounds.min_x)) + 6;
    const int label_y =
        static_cast<int>(std::lround(cb.bounds.min_y)) + 6 +
        (near_origin ? static_cast<int>(cb.layer) * ((frame.width >= 960U) ? 26 : 16) : 0);
    const std::string label = cb.clip_id.empty() ? cb.track_id : cb.clip_id;
    draw_label_badge(frame.pixels.data(), frame.width, frame.height, frame.stride, label_x, label_y,
                     label, color);
  }
}

nlohmann::json serialize_frame_bounds(std::int64_t timestamp_ms,
                                      const std::vector<editor::ClipBounds>& layers) {
  nlohmann::json layer_arr = nlohmann::json::array();
  for (const editor::ClipBounds& cb : layers) {
    const double cx = 0.5 * (cb.bounds.min_x + cb.bounds.max_x);
    const double cy = 0.5 * (cb.bounds.min_y + cb.bounds.max_y);
    nlohmann::json corners_arr = nlohmann::json::array();
    for (const core::Vec2& p : cb.bounds.corners) {
      corners_arr.push_back({p.x, p.y});
    }
    layer_arr.push_back({
        {"clip_id", cb.clip_id},
        {"track_id", cb.track_id},
        {"layer", cb.layer},
        {"center", {cx, cy}},
        {"corners", std::move(corners_arr)},
        {"aabb", {cb.bounds.min_x, cb.bounds.min_y, cb.bounds.width(), cb.bounds.height()}},
        {"rotation_deg", cb.bounds.rotation_deg},
        {"clipped_empty", cb.bounds.clipped_empty},
    });
  }
  return {
      {"timestamp_ms", timestamp_ms},
      {"layers", std::move(layer_arr)},
  };
}

std::optional<SafeAreaSpec> parse_safe_area_spec(std::string_view text) {
  const std::string lower = to_lower_ascii(text);
  if (lower.empty() || lower == "auto") {
    return SafeAreaSpec{SafeAreaMode::auto_detect, 0.0, 0.0, 0.0, 0.0};
  }
  if (lower == "vertical-9x16") {
    return SafeAreaSpec{SafeAreaMode::vertical_9x16, 12.0, 14.0, 18.0, 6.0};
  }
  if (lower == "reels-ads") {
    return SafeAreaSpec{SafeAreaMode::reels_ads, 14.0, 6.0, 35.0, 6.0};
  }
  if (lower == "title-safe") {
    return SafeAreaSpec{SafeAreaMode::title_safe, 10.0, 10.0, 10.0, 10.0};
  }

  const auto parts = split_char(text, ',');
  if (parts.size() != 4U) {
    return std::nullopt;
  }
  const auto t = parse_finite_double(parts[0]);
  const auto r = parse_finite_double(parts[1]);
  const auto b = parse_finite_double(parts[2]);
  const auto l = parse_finite_double(parts[3]);
  if (!t || !r || !b || !l) {
    return std::nullopt;
  }
  if (*t < 0.0 || *r < 0.0 || *b < 0.0 || *l < 0.0) {
    return std::nullopt;
  }
  double tp = *t;
  double rp = *r;
  double bp = *b;
  double lp = *l;
  const double max_v = std::max({tp, rp, bp, lp});
  const bool any_fractional = (tp > 0.0 && tp < 1.0) || (rp > 0.0 && rp < 1.0) ||
                              (bp > 0.0 && bp < 1.0) || (lp > 0.0 && lp < 1.0);
  if (max_v <= 0.45 && (any_fractional || max_v == 0.0)) {
    tp *= 100.0;
    rp *= 100.0;
    bp *= 100.0;
    lp *= 100.0;
  }
  if (tp > 45.0 || rp > 45.0 || bp > 45.0 || lp > 45.0) {
    return std::nullopt;
  }
  if (tp + bp >= 90.0 || lp + rp >= 90.0) {
    return std::nullopt;
  }
  return SafeAreaSpec{SafeAreaMode::custom, tp, rp, bp, lp};
}

ResolvedSafeArea resolve_safe_area(const SafeAreaSpec& spec, std::uint32_t width,
                                   std::uint32_t height) {
  SafeAreaMode mode = spec.mode;
  if (mode == SafeAreaMode::auto_detect) {
    mode = (height > width) ? SafeAreaMode::vertical_9x16 : SafeAreaMode::title_safe;
  }
  switch (mode) {
    case SafeAreaMode::vertical_9x16:
      return ResolvedSafeArea{"vertical-9x16", 12.0, 14.0, 18.0, 6.0, false};
    case SafeAreaMode::reels_ads:
      return ResolvedSafeArea{"reels-ads", 14.0, 6.0, 35.0, 6.0, false};
    case SafeAreaMode::title_safe:
      return ResolvedSafeArea{"title-safe", 10.0, 10.0, 10.0, 10.0, true};
    case SafeAreaMode::custom:
      return ResolvedSafeArea{"custom", spec.top_pct, spec.right_pct, spec.bottom_pct,
                              spec.left_pct, false};
    case SafeAreaMode::auto_detect:
      break;
  }
  return ResolvedSafeArea{"title-safe", 10.0, 10.0, 10.0, 10.0, true};
}

void draw_safe_area_overlay_bgra(editor::GrabbedFrame& frame, const ResolvedSafeArea& safe) {
  if (frame.width < 4U || frame.height < 4U || frame.pixels.empty()) {
    return;
  }
  const int W = static_cast<int>(frame.width);
  const int H = static_cast<int>(frame.height);

  auto draw_dashed_rect = [&](int x0, int y0, int x1, int y1, BgraColor color, int thick) {
    const BgraColor shadow{0, 0, 0, 180};
    constexpr int kDash = 10;
    constexpr int kGap = 6;
    constexpr int kPeriod = kDash + kGap;
    for (int x = x0; x <= x1; ++x) {
      if (((x - x0) % kPeriod) < kDash) {
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x, y0 - 1, 1,
                  thick + 2, shadow);
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x, y0, 1, thick,
                  color);
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x, y1 - thick, 1,
                  thick + 2, shadow);
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x, y1 - thick + 1, 1,
                  thick, color);
      }
    }
    for (int y = y0; y <= y1; ++y) {
      if (((y - y0) % kPeriod) < kDash) {
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x0 - 1, y,
                  thick + 2, 1, shadow);
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x0, y, thick, 1,
                  color);
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x1 - thick, y,
                  thick + 2, 1, shadow);
        fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x1 - thick + 1, y,
                  thick, 1, color);
      }
    }
  };

  const int x0 = std::clamp(static_cast<int>(std::lround((safe.left_pct / 100.0) * W)), 1, W - 2);
  const int y0 = std::clamp(static_cast<int>(std::lround((safe.top_pct / 100.0) * H)), 1, H - 2);
  const int x1 =
      std::clamp(static_cast<int>(std::lround((1.0 - safe.right_pct / 100.0) * W)), x0 + 1, W - 2);
  const int y1 =
      std::clamp(static_cast<int>(std::lround((1.0 - safe.bottom_pct / 100.0) * H)), y0 + 1, H - 2);
  const int thick = (frame.width >= 960U) ? 2 : 1;

  // Light dark tint outside the safe zone so HUD/ad-exclusion margins are immediately legible.
  const BgraColor margin_tint{20, 20, 90, 56};
  fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, 0, 0, W, y0, margin_tint);
  fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, 0, y1 + 1, W, H - y1 - 1,
            margin_tint);
  fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, 0, y0, x0, y1 - y0 + 1,
            margin_tint);
  fill_rect(frame.pixels.data(), frame.width, frame.height, frame.stride, x1 + 1, y0, W - x1 - 1,
            y1 - y0 + 1, margin_tint);

  if (safe.dual_action_title) {
    const int ax0 = std::clamp(static_cast<int>(std::lround(0.05 * W)), 1, W - 2);
    const int ay0 = std::clamp(static_cast<int>(std::lround(0.05 * H)), 1, H - 2);
    const int ax1 = std::clamp(static_cast<int>(std::lround(0.95 * W)), ax0 + 1, W - 2);
    const int ay1 = std::clamp(static_cast<int>(std::lround(0.95 * H)), ay0 + 1, H - 2);
    draw_dashed_rect(ax0, ay0, ax1, ay1, BgraColor{255, 224, 0, 235}, thick);
    draw_label_badge(frame.pixels.data(), frame.width, frame.height, frame.stride, ax0 + 6, ay0 + 6,
                     "ACTION-SAFE 5%", BgraColor{255, 224, 0, 255});
  }

  const BgraColor safe_color{50, 215, 255, 245};  // Vivid amber-gold
  draw_dashed_rect(x0, y0, x1, y1, safe_color, thick);
  const std::string label = "SAFE: " + safe.preset;
  draw_label_badge(frame.pixels.data(), frame.width, frame.height, frame.stride, x0 + 6, y0 + 6,
                   label, safe_color);
}

nlohmann::json serialize_safe_area(const ResolvedSafeArea& safe) {
  const double rx = safe.left_pct / 100.0;
  const double ry = safe.top_pct / 100.0;
  const double rw = std::max(0.0, 1.0 - (safe.left_pct + safe.right_pct) / 100.0);
  const double rh = std::max(0.0, 1.0 - (safe.top_pct + safe.bottom_pct) / 100.0);
  return {
      {"preset", safe.preset},
      {"top_pct", safe.top_pct},
      {"right_pct", safe.right_pct},
      {"bottom_pct", safe.bottom_pct},
      {"left_pct", safe.left_pct},
      {"rect_norm", {rx, ry, rw, rh}},
  };
}

void draw_cell_badge_bgra(editor::GrabbedFrame& frame, std::string_view label) {
  if (frame.width < 16U || frame.height < 16U || frame.pixels.empty() || label.empty()) {
    return;
  }
  draw_label_badge(frame.pixels.data(), frame.width, frame.height, frame.stride, 4, 4, label,
                   BgraColor{255, 224, 0, 255});
}

}  // namespace yacut::cli
