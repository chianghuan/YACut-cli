// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "audio_waveform_render.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/grab_common.hpp"

namespace yacut::cli {
namespace {

constexpr std::uint32_t kWidth = 1600U;
constexpr std::uint32_t kHeight = 520U;

struct Color {
  std::uint8_t b = 0;
  std::uint8_t g = 0;
  std::uint8_t r = 0;
  std::uint8_t a = 255;
};

struct Canvas {
  std::uint32_t w = kWidth;
  std::uint32_t h = kHeight;
  std::vector<std::uint8_t> pixels;

  Canvas() : pixels(static_cast<std::size_t>(w) * h * 4U, 0U) {}

  void clear(Color c) noexcept {
    for (std::size_t i = 0; i < pixels.size(); i += 4U) {
      pixels[i + 0U] = c.b;
      pixels[i + 1U] = c.g;
      pixels[i + 2U] = c.r;
      pixels[i + 3U] = c.a;
    }
  }

  void blend_px(int x, int y, Color c, float alpha_scale = 1.0F) noexcept {
    if (x < 0 || y < 0 || x >= static_cast<int>(w) || y >= static_cast<int>(h)) {
      return;
    }
    const float a = std::clamp((static_cast<float>(c.a) / 255.0F) * alpha_scale, 0.0F, 1.0F);
    if (a <= 0.0F) {
      return;
    }
    std::uint8_t* dst = pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4U;
    const float inv = 1.0F - a;
    dst[0] = static_cast<std::uint8_t>(std::lround(dst[0] * inv + c.b * a));
    dst[1] = static_cast<std::uint8_t>(std::lround(dst[1] * inv + c.g * a));
    dst[2] = static_cast<std::uint8_t>(std::lround(dst[2] * inv + c.r * a));
    dst[3] = 255U;
  }

  void fill_rect(int x0, int y0, int rw, int rh, Color c) noexcept {
    const int xs = std::max(0, x0);
    const int ys = std::max(0, y0);
    const int xe = std::min(static_cast<int>(w), x0 + rw);
    const int ye = std::min(static_cast<int>(h), y0 + rh);
    for (int y = ys; y < ye; ++y) {
      for (int x = xs; x < xe; ++x) {
        blend_px(x, y, c);
      }
    }
  }

  void hline(int x0, int x1, int y, Color c, int dash = 0) noexcept {
    if (x0 > x1) {
      std::swap(x0, x1);
    }
    for (int x = x0; x <= x1; ++x) {
      if (dash > 0 && ((x - x0) / dash) % 2 == 1) {
        continue;
      }
      blend_px(x, y, c);
    }
  }

  void vline(int x, int y0, int y1, Color c, int dash = 0) noexcept {
    if (y0 > y1) {
      std::swap(y0, y1);
    }
    for (int y = y0; y <= y1; ++y) {
      if (dash > 0 && ((y - y0) / dash) % 2 == 1) {
        continue;
      }
      blend_px(x, y, c);
    }
  }

  void line(double x0, double y0, double x1, double y1, double radius, Color c) noexcept {
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    const double len_sq = dx * dx + dy * dy;
    const int min_x = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - radius - 1.0)));
    const int max_x = std::min(static_cast<int>(w) - 1,
                               static_cast<int>(std::ceil(std::max(x0, x1) + radius + 1.0)));
    const int min_y = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - radius - 1.0)));
    const int max_y = std::min(static_cast<int>(h) - 1,
                               static_cast<int>(std::ceil(std::max(y0, y1) + radius + 1.0)));
    for (int y = min_y; y <= max_y; ++y) {
      const double py = static_cast<double>(y) + 0.5;
      for (int x = min_x; x <= max_x; ++x) {
        const double px = static_cast<double>(x) + 0.5;
        double t = 0.0;
        if (len_sq > 1e-6) {
          t = std::clamp(((px - x0) * dx + (py - y0) * dy) / len_sq, 0.0, 1.0);
        }
        const double dist = std::hypot(px - (x0 + t * dx), py - (y0 + t * dy));
        if (dist <= radius + 0.7) {
          const float cov = static_cast<float>(std::clamp(radius + 0.5 - dist, 0.0, 1.0));
          if (cov > 0.0F) {
            blend_px(x, y, c, cov);
          }
        }
      }
    }
  }
};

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
    case '-': return {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    case '+': return {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
    case '.': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
    case ':': return {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00};
    case '|': return {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
    case '/': return {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
    case ' ': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    default:  return {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  }
}

void draw_text(Canvas& cv, int x, int y, int scale, Color c, std::string_view text) noexcept {
  int pen = x;
  for (char ch : text) {
    const auto rows = glyph_5x7(ch);
    for (int r = 0; r < 7; ++r) {
      const std::uint8_t bits = rows[static_cast<std::size_t>(r)];
      for (int col = 0; col < 5; ++col) {
        if ((bits & (1U << (4 - col))) != 0U) {
          cv.fill_rect(pen + col * scale, y + r * scale, scale, scale, c);
        }
      }
    }
    pen += 6 * scale;
  }
}

std::string fmt_double(const char* fmt, double val) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), fmt, std::isfinite(val) ? val : 0.0);
  return std::string(buf);
}

std::string fmt_db_or_inf(double val) {
  if (!std::isfinite(val)) {
    return "-INF";
  }
  return fmt_double("%.1f", val);
}
std::string fmt_time_sec(std::int64_t ms) {
  const double s = static_cast<double>(std::max<std::int64_t>(0, ms)) / 1000.0;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.1fs", s);
  return std::string(buf);
}

}  // namespace

core::Status render_audio_waveform_png(const AudioWaveformRenderInput& input,
                                       std::string_view output_path) {
  if (output_path.empty()) {
    return core::ErrorCode::invalid_argument;
  }

  Canvas cv;
  const Color bg{22, 18, 16, 255};
  const Color panel_bg{34, 28, 25, 255};
  const Color border{68, 60, 56, 255};
  const Color grid{52, 46, 42, 255};
  const Color text_hi{242, 240, 236, 255};
  const Color text_dim{170, 165, 160, 255};
  const Color wave_fill{235, 195, 30, 195};    // Cyan BGRA
  const Color wave_edge{255, 235, 90, 255};    // Bright cyan edge
  const Color silence_bg{60, 55, 220, 88};     // Translucent red
  const Color cut_line{225, 225, 225, 175};    // White/gray dashed cut
  const Color beat_tick{60, 210, 255, 225};    // Gold beat tick
  const Color drop_tri{40, 140, 255, 255};     // Orange drop triangle
  const Color lufs_line{110, 235, 130, 255};   // Mint green LUFS curve
  const Color ref_14{80, 190, 255, 190};       // Amber -14 LUFS
  const Color ref_16{255, 185, 80, 190};       // Sky -16 LUFS

  cv.clear(bg);

  // Layout coordinates.
  constexpr int kPadL = 78;
  constexpr int kPadR = 24;
  constexpr int kPlotW = static_cast<int>(kWidth) - kPadL - kPadR;
  constexpr int kHeaderH = 44;
  constexpr int kWaveTop = 58;
  constexpr int kWaveH = 224;
  constexpr int kWaveBot = kWaveTop + kWaveH;
  constexpr int kWaveMid = kWaveTop + kWaveH / 2;
  constexpr int kLufsTop = 316;
  constexpr int kLufsH = 166;
  constexpr int kLufsBot = kLufsTop + kLufsH;

  // 1) Top summary bar.
  cv.fill_rect(0, 0, static_cast<int>(kWidth), kHeaderH, Color{30, 25, 22, 255});
  cv.hline(0, static_cast<int>(kWidth) - 1, kHeaderH - 1, border);
  std::string summary = "AUDIO DIAGNOSTIC  |  DUR " + fmt_time_sec(input.duration_ms) +
                        "  |  INT " + fmt_db_or_inf(input.integrated_lufs) + " LUFS" +
                        "  |  TP " + fmt_db_or_inf(input.true_peak_dbtp) + " DBTP" +
                        "  |  LRA " + fmt_double("%.1f", input.lra_lu) + " LU";
  if (input.estimated_bpm > 0.5) {
    summary += "  |  BPM " + fmt_double("%.1f", input.estimated_bpm);
  }
  draw_text(cv, 20, 15, 2, text_hi, summary);

  // 2) Panel backgrounds & borders.
  cv.fill_rect(kPadL, kWaveTop, kPlotW, kWaveH, panel_bg);
  cv.fill_rect(kPadL, kLufsTop, kPlotW, kLufsH, panel_bg);
  cv.hline(kPadL, kPadL + kPlotW - 1, kWaveTop, border);
  cv.hline(kPadL, kPadL + kPlotW - 1, kWaveBot, border);
  cv.vline(kPadL, kWaveTop, kWaveBot, border);
  cv.vline(kPadL + kPlotW - 1, kWaveTop, kWaveBot, border);
  cv.hline(kPadL, kPadL + kPlotW - 1, kLufsTop, border);
  cv.hline(kPadL, kPadL + kPlotW - 1, kLufsBot, border);
  cv.vline(kPadL, kLufsTop, kLufsBot, border);
  cv.vline(kPadL + kPlotW - 1, kLufsTop, kLufsBot, border);

  const double dur_ms = std::max(1.0, static_cast<double>(input.duration_ms));
  auto ms_to_x = [&](double ms) -> int {
    const double frac = std::clamp(ms / dur_ms, 0.0, 1.0);
    return kPadL + static_cast<int>(std::lround(frac * static_cast<double>(kPlotW - 1)));
  };

  // 3) Upper panel: waveform grid, silence bands, cyan envelope, cuts, beats & drops.
  cv.hline(kPadL + 1, kPadL + kPlotW - 2, kWaveMid, grid);
  draw_text(cv, 12, kWaveTop + 4, 1, text_dim, "WAVEFORM");
  draw_text(cv, 16, kWaveTop + 18, 1, text_dim, "+1.0");
  draw_text(cv, 22, kWaveMid - 3, 1, text_dim, "0.0");
  draw_text(cv, 16, kWaveBot - 12, 1, text_dim, "-1.0");

  for (const auto& sil : input.silence_segments) {
    const int x0 = ms_to_x(static_cast<double>(sil.start_ms));
    const int x1 = std::max(x0 + 1, ms_to_x(static_cast<double>(sil.end_ms)));
    cv.fill_rect(x0, kWaveTop + 1, x1 - x0, kWaveH - 2, silence_bg);
  }

  if (!input.peaks.empty()) {
    const double half_h = static_cast<double>(kWaveH) * 0.44;
    for (int px = 0; px < kPlotW; ++px) {
      const double t0 = (static_cast<double>(px) / static_cast<double>(kPlotW)) * dur_ms;
      const double t1 = (static_cast<double>(px + 1) / static_cast<double>(kPlotW)) * dur_ms;
      const std::size_t idx0 = std::min<std::size_t>(
          input.peaks.size() - 1U,
          static_cast<std::size_t>(std::floor((t0 / dur_ms) * input.peaks.size())));
      const std::size_t idx1 = std::min<std::size_t>(
          input.peaks.size() - 1U,
          static_cast<std::size_t>(std::ceil((t1 / dur_ms) * input.peaks.size())));
      float peak = 0.0F;
      for (std::size_t i = idx0; i <= idx1; ++i) {
        peak = std::max(peak, std::clamp(input.peaks[i].peak_linear, 0.0F, 1.0F));
      }
      const int amp = static_cast<int>(std::lround(static_cast<double>(peak) * half_h));
      const int x = kPadL + px;
      if (amp > 0) {
        cv.vline(x, kWaveMid - amp, kWaveMid + amp, wave_fill);
        cv.blend_px(x, kWaveMid - amp, wave_edge);
        cv.blend_px(x, kWaveMid + amp, wave_edge);
      }
    }
  }

  for (std::int64_t cut_ms : input.video_cuts_ms) {
    if (cut_ms <= 0 || cut_ms >= input.duration_ms) {
      continue;
    }
    const int x = ms_to_x(static_cast<double>(cut_ms));
    cv.vline(x, kWaveTop + 2, kWaveBot - 2, cut_line, 5);
  }

  for (std::int64_t beat_ms : input.beat_timestamps_ms) {
    const int x = ms_to_x(static_cast<double>(beat_ms));
    cv.vline(x, kWaveBot - 12, kWaveBot - 2, beat_tick);
  }

  for (std::int64_t drop_ms : input.energy_drops_ms) {
    const int cx = ms_to_x(static_cast<double>(drop_ms));
    const int tip_y = kWaveBot - 14;
    for (int dy = 0; dy < 10; ++dy) {
      const int hw = (dy * 7) / 9;
      cv.hline(cx - hw, cx + hw, tip_y + dy, drop_tri);
    }
  }

  // 4) Lower panel: short-term LUFS curve + -14 / -16 LUFS reference lines.
  constexpr double kMinLufs = -54.0;
  constexpr double kMaxLufs = -4.0;
  auto lufs_to_y = [&](double lufs) -> int {
    const double norm =
        std::clamp((lufs - kMinLufs) / (kMaxLufs - kMinLufs), 0.0, 1.0);
    return kLufsBot - 6 -
           static_cast<int>(std::lround(norm * static_cast<double>(kLufsH - 12)));
  };

  draw_text(cv, 12, kLufsTop - 11, 1, text_dim, "ST LUFS");
  for (int db : {-6, -14, -16, -24, -36, -48}) {
    const int y = lufs_to_y(static_cast<double>(db));
    const bool is_ref14 = (db == -14);
    const bool is_ref16 = (db == -16);
    const Color line_c = is_ref14 ? ref_14 : (is_ref16 ? ref_16 : grid);
    cv.hline(kPadL + 1, kPadL + kPlotW - 2, y, line_c, (is_ref14 || is_ref16) ? 6 : 0);
    const int lbl_y = is_ref14 ? (y - 6) : (is_ref16 ? (y + 1) : (y - 3));
    draw_text(cv, 24, lbl_y, 1, (is_ref14 || is_ref16) ? line_c : text_dim,
              std::to_string(db));
  }

  if (input.short_term_lufs.size() >= 2U) {
    for (std::size_t i = 1; i < input.short_term_lufs.size(); ++i) {
      const auto& a = input.short_term_lufs[i - 1U];
      const auto& b = input.short_term_lufs[i];
      const double x0 = static_cast<double>(ms_to_x(0.5 * (a.start_ms + a.end_ms)));
      const double y0 = static_cast<double>(lufs_to_y(a.lufs));
      const double x1 = static_cast<double>(ms_to_x(0.5 * (b.start_ms + b.end_ms)));
      const double y1 = static_cast<double>(lufs_to_y(b.lufs));
      cv.line(x0, y0, x1, y1, 1.35, lufs_line);
    }
  } else if (input.short_term_lufs.size() == 1U) {
    const int y = lufs_to_y(input.short_term_lufs[0].lufs);
    cv.hline(kPadL + 2, kPadL + kPlotW - 3, y, lufs_line);
  }

  // 5) Bottom time axis ticks + legend.
  constexpr int kTimeTicks = 8;
  for (int i = 0; i <= kTimeTicks; ++i) {
    const double ms = (dur_ms * i) / kTimeTicks;
    const int x = ms_to_x(ms);
    cv.vline(x, kLufsBot, kLufsBot + 5, text_dim);
    const std::string lbl = fmt_time_sec(static_cast<std::int64_t>(std::llround(ms)));
    const int lx = std::clamp(x - 14, kPadL, static_cast<int>(kWidth) - 52);
    draw_text(cv, lx, kLufsBot + 10, 1, text_dim, lbl);
  }
  draw_text(cv, kPadL, kWaveBot + 10, 1, wave_edge, "CYAN:WAVE");
  draw_text(cv, kPadL + 90, kWaveBot + 10, 1, Color{90, 90, 240, 255}, "RED:SILENCE");
  draw_text(cv, kPadL + 195, kWaveBot + 10, 1, cut_line, "DASH:CUTS");
  draw_text(cv, kPadL + 290, kWaveBot + 10, 1, beat_tick, "GOLD:BEATS");
  draw_text(cv, kPadL + 390, kWaveBot + 10, 1, drop_tri, "ORANGE:DROPS");
  draw_text(cv, kPadL + 505, kWaveBot + 10, 1, ref_14, "DASH:-14/-16 LUFS");

  // 6) Encode BGRA canvas to PNG via existing encoder chain.
  core::BackendRegistry backends;
  register_platform_backends(backends);
  auto encoders = editor::detail::create_image_encoders(&backends);
  hal::ImageInput img{};
  img.data = cv.pixels.data();
  img.width = cv.w;
  img.height = cv.h;
  img.stride = cv.w * 4U;
  img.format = hal::PixelFormat::bgra8;
  const hal::ImageEncodeOptions enc_opts =
      editor::detail::make_image_encode_options(hal::ImageEncodeFormat::png, 90, 85, false);
  return editor::detail::encode_image_to_file(encoders, img, output_path, enc_opts);
}

}  // namespace yacut::cli
