// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/text_animator.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace yacut::text {
namespace {

std::uint32_t unbiased_bounded_u32(std::uint64_t& state, std::uint32_t bound) noexcept {
  if (bound <= 1U) return 0U;
  const std::uint64_t threshold = (0ULL - static_cast<std::uint64_t>(bound)) % bound;
  while (true) {
    const std::uint64_t r = splitmix64_next(state);
    if (r >= threshold) return static_cast<std::uint32_t>(r % bound);
  }
}

// 解析求三次贝塞尔 Y(s) 在 s ∈ [0,1] 上的 [min, max]（含端点 0 与 1）。
std::pair<double, double> bezier_y_extrema(double y1, double y2) noexcept {
  double lo = 0.0;
  double hi = 1.0;
  const double a = 3.0 * y1 - 3.0 * y2 + 1.0;
  const double b = -4.0 * y1 + 2.0 * y2;
  const double c = y1;
  auto eval_y = [&](double s) {
    const double u = 1.0 - s;
    return 3.0 * u * u * s * y1 + 3.0 * u * s * s * y2 + s * s * s;
  };
  auto check_root = [&](double s) {
    if (s > 0.0 && s < 1.0) {
      const double y = eval_y(s);
      lo = std::min(lo, y);
      hi = std::max(hi, y);
    }
  };
  if (std::fabs(a) < 1e-9) {
    if (std::fabs(b) > 1e-9) check_root(-c / b);
  } else {
    const double disc = b * b - 4.0 * a * c;
    if (disc >= 0.0) {
      const double sq = std::sqrt(disc);
      check_root((-b - sq) / (2.0 * a));
      check_root((-b + sq) / (2.0 * a));
    }
  }
  return {lo, hi};
}

}  // namespace

std::uint64_t splitmix64_next(std::uint64_t& state) noexcept {
  std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

std::vector<std::uint32_t> deterministic_shuffle_indices(std::uint32_t count, std::uint64_t seed) {
  std::vector<std::uint32_t> out(count);
  std::iota(out.begin(), out.end(), 0U);
  std::uint64_t state = seed;
  for (std::uint32_t i = count; i > 1U; --i) {
    const std::uint32_t j = unbiased_bounded_u32(state, i);
    std::swap(out[i - 1U], out[j]);
  }
  return out;
}

TextAnimatorSpec make_preset_animator(TextAnimatorPreset preset, double duration_ms) {
  TextAnimatorSpec s;
  s.duration_ms = std::max(1.0, duration_ms);
  switch (preset) {
    case TextAnimatorPreset::typewriter:
      s.phase = TextAnimatorPhase::in;
      s.unit = TextAnimatorUnit::grapheme;
      s.overlap = 0.0;
      s.easing = core::EasingKind::hold;
      s.opacity = 0.0F;
      break;
    case TextAnimatorPreset::fade_up:
      s.phase = TextAnimatorPhase::in;
      s.unit = TextAnimatorUnit::grapheme;
      s.overlap = 0.6;
      s.easing = core::EasingKind::ease_out;
      s.offset_y = 24.0F;
      s.opacity = 0.0F;
      break;
    case TextAnimatorPreset::pop_in:
      s.phase = TextAnimatorPhase::in;
      s.unit = TextAnimatorUnit::word;
      s.overlap = 0.4;
      s.easing = core::EasingKind::bezier;
      s.ease = {0.34F, 1.56F, 0.64F, 1.0F};
      s.scale_x = 0.0F;
      s.scale_y = 0.0F;
      s.opacity = 0.0F;
      break;
    case TextAnimatorPreset::wave_loop:
      s.phase = TextAnimatorPhase::loop;
      s.unit = TextAnimatorUnit::grapheme;
      s.order_space = TextOrderSpace::visual;
      s.period_ms = std::max(100.0, duration_ms);
      s.overlap = 0.7;
      s.easing = core::EasingKind::linear;
      s.offset_y = -12.0F;
      break;
  }
  return s;
}

AnimBoundsPadding compute_anim_padding(const CachedTextLayout& layout,
                                       const std::vector<TextAnimatorSpec>& animators) {
  AnimBoundsPadding pad;
  float max_unit_w = 0.0F;
  float max_unit_h = 0.0F;
  for (const auto& gu : layout.graphemes) {
    max_unit_w = std::max(max_unit_w, gu.width);
    max_unit_h = std::max(max_unit_h, gu.height);
  }
  const float max_diag_half = 0.5F * std::hypot(max_unit_w, max_unit_h);

  for (const auto& spec : animators) {
    double lo_w = 0.0;
    double hi_w = 1.0;
    if (spec.easing == core::EasingKind::bezier) {
      auto [ey_lo, ey_hi] = bezier_y_extrema(spec.ease[1], spec.ease[3]);
      if (spec.phase == TextAnimatorPhase::in) {
        lo_w = std::min(0.0, 1.0 - ey_hi);
        hi_w = std::max(1.0, 1.0 - ey_lo);
      } else {
        lo_w = ey_lo;
        hi_w = ey_hi;
      }
    }
    const float max_mag = static_cast<float>(std::max(std::fabs(lo_w), std::fabs(hi_w)));

    const float dx_min = std::min(spec.offset_x * static_cast<float>(lo_w),
                                  spec.offset_x * static_cast<float>(hi_w));
    const float dx_max = std::max(spec.offset_x * static_cast<float>(lo_w),
                                  spec.offset_x * static_cast<float>(hi_w));
    const float dy_min = std::min(spec.offset_y * static_cast<float>(lo_w),
                                  spec.offset_y * static_cast<float>(hi_w));
    const float dy_max = std::max(spec.offset_y * static_cast<float>(lo_w),
                                  spec.offset_y * static_cast<float>(hi_w));
    pad.left += std::max(0.0F, -dx_min);
    pad.right += std::max(0.0F, dx_max);
    pad.top += std::max(0.0F, -dy_min);
    pad.bottom += std::max(0.0F, dy_max);

    const float max_sx = std::max(1.0F, 1.0F + std::fabs(spec.scale_x - 1.0F) * max_mag);
    const float max_sy = std::max(1.0F, 1.0F + std::fabs(spec.scale_y - 1.0F) * max_mag);
    pad.left += 0.5F * max_unit_w * (max_sx - 1.0F);
    pad.right += 0.5F * max_unit_w * (max_sx - 1.0F);
    pad.top += 0.5F * max_unit_h * (max_sy - 1.0F);
    pad.bottom += 0.5F * max_unit_h * (max_sy - 1.0F);

    if (std::fabs(spec.rotation_deg) > 1e-4F) {
      const float rx = std::max(0.0F, max_diag_half * max_sx - 0.5F * max_unit_w);
      const float ry = std::max(0.0F, max_diag_half * max_sy - 0.5F * max_unit_h);
      pad.left += rx;
      pad.right += rx;
      pad.top += ry;
      pad.bottom += ry;
    }

    if (std::fabs(spec.tracking_offset) > 1e-4F && !layout.graphemes.empty()) {
      const float trk =
          std::fabs(spec.tracking_offset) * max_mag * static_cast<float>(layout.graphemes.size()) * 0.5F;
      pad.left += trk;
      pad.right += trk;
    }
  }
  return pad;
}

}  // namespace yacut::text
