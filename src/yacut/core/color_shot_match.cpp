// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/color_analysis.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "yacut/core/color_analysis_internal.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::core {
namespace {

constexpr std::size_t kShotMatchLumaBins = 256U;
constexpr std::size_t kShotMatchZones = 3U;  // 0: Shadows, 1: Midtones, 2: Highlights

struct OklabChromaZoneStats {
  std::array<float, 2> mean{0.0F, 0.0F};
  std::array<float, 2> stddev{0.0F, 0.0F};
  float weight_fraction = 0.0F;
};

struct OklabZoneProfile {
  OklabStats global{};
  std::array<double, kShotMatchLumaBins> luma_hist{};
  std::array<OklabChromaZoneStats, kShotMatchZones> zones{};
};

struct ShotMatchModel {
  std::array<float, kShotMatchLumaBins> luma_lut{};
  std::array<OklabChromaZoneStats, kShotMatchZones> src_zones{};
  std::array<OklabChromaZoneStats, kShotMatchZones> ref_zones{};
  std::array<std::array<float, 2>, kShotMatchZones> zone_scales{};
  float strength = 1.0F;
};

float smoothstep01(float edge0, float edge1, float x) noexcept {
  if (edge1 <= edge0) {
    return (x >= edge1) ? 1.0F : 0.0F;
  }
  const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0F, 1.0F);
  return t * t * (3.0F - 2.0F * t);
}

// Smooth partition-of-unity luminance zone weights (w0 + w1 + w2 == 1.0).
std::array<float, kShotMatchZones> compute_luma_zone_weights(float luma) noexcept {
  const float w_shadow = 1.0F - smoothstep01(0.15F, 0.50F, luma);
  const float w_high = smoothstep01(0.50F, 0.85F, luma);
  const float w_mid = std::max(0.0F, 1.0F - w_shadow - w_high);
  return {w_shadow, w_mid, w_high};
}

OklabZoneProfile collect_oklab_zone_profile(std::span<const ColorFrameView> frames) {
  const auto& lut = detail::srgb_u8_to_linear_lut();
  std::array<double, 3> sum{0.0, 0.0, 0.0};
  std::array<double, 3> sum_sq{0.0, 0.0, 0.0};
  std::array<double, kShotMatchZones> zone_w{};
  std::array<std::array<double, 2>, kShotMatchZones> zone_sum{};
  std::array<std::array<double, 2>, kShotMatchZones> zone_sum_sq{};
  OklabZoneProfile profile{};
  std::uint64_t count = 0ULL;

  for (const auto& frame : frames) {
    if (!detail::is_valid_frame(frame)) {
      continue;
    }
    const std::uint32_t step = detail::compute_sample_step(frame.width, frame.height);
    for (std::uint32_t y = 0; y < frame.height; y += step) {
      const std::uint8_t* row = frame.bgra + static_cast<std::size_t>(y) * frame.stride;
      for (std::uint32_t x = 0; x < frame.width; x += step) {
        const std::uint8_t* px = row + static_cast<std::size_t>(x) * 4U;
        const std::array<float, 3> lin{lut[px[2]], lut[px[1]], lut[px[0]]};
        const std::array<float, 3> lab = linear_rec709_to_oklab(lin);
        const float luma = std::clamp(lab[0], 0.0F, 1.0F);

        for (std::size_t c = 0; c < 3U; ++c) {
          const double v = static_cast<double>(lab[c]);
          sum[c] += v;
          sum_sq[c] += v * v;
        }

        const std::size_t bin = std::min<std::size_t>(
            kShotMatchLumaBins - 1U,
            static_cast<std::size_t>(
                std::lround(luma * static_cast<float>(kShotMatchLumaBins - 1U))));
        profile.luma_hist[bin] += 1.0;

        const std::array<float, kShotMatchZones> zw = compute_luma_zone_weights(luma);
        const double a = static_cast<double>(lab[1]);
        const double b = static_cast<double>(lab[2]);
        for (std::size_t z = 0; z < kShotMatchZones; ++z) {
          const double w = static_cast<double>(zw[z]);
          if (w <= 0.0) {
            continue;
          }
          zone_w[z] += w;
          zone_sum[z][0] += w * a;
          zone_sum[z][1] += w * b;
          zone_sum_sq[z][0] += w * a * a;
          zone_sum_sq[z][1] += w * b * b;
        }
        ++count;
      }
    }
  }

  if (count == 0ULL) {
    return profile;
  }

  const double inv_n = 1.0 / static_cast<double>(count);
  for (std::size_t c = 0; c < 3U; ++c) {
    const double mean = sum[c] * inv_n;
    const double var = std::max(0.0, sum_sq[c] * inv_n - mean * mean);
    profile.global.mean[c] = static_cast<float>(mean);
    profile.global.stddev[c] = static_cast<float>(std::sqrt(var));
  }

  // Bayesian shrinkage toward global chroma stats when a luminance zone is sparsely populated
  // (e.g., night shot with almost no highlights) prevents outlier noise from tinting empty zones.
  for (std::size_t z = 0; z < kShotMatchZones; ++z) {
    const float frac = static_cast<float>(zone_w[z] * inv_n);
    profile.zones[z].weight_fraction = frac;
    const float trust = std::clamp(frac / 0.05F, 0.0F, 1.0F);
    if (zone_w[z] > 1e-6) {
      const double inv_w = 1.0 / zone_w[z];
      for (std::size_t c = 0; c < 2U; ++c) {
        const double zm = zone_sum[z][c] * inv_w;
        const double zv = std::max(0.0, zone_sum_sq[z][c] * inv_w - zm * zm);
        const float z_mean = static_cast<float>(zm);
        const float z_std = static_cast<float>(std::sqrt(zv));
        profile.zones[z].mean[c] =
            profile.global.mean[c + 1U] + trust * (z_mean - profile.global.mean[c + 1U]);
        profile.zones[z].stddev[c] =
            profile.global.stddev[c + 1U] + trust * (z_std - profile.global.stddev[c + 1U]);
      }
    } else {
      profile.zones[z].mean = {profile.global.mean[1], profile.global.mean[2]};
      profile.zones[z].stddev = {profile.global.stddev[1], profile.global.stddev[2]};
    }
  }
  return profile;
}

std::array<float, kShotMatchLumaBins> build_regularized_cdf(
    const std::array<double, kShotMatchLumaBins>& hist) {
  std::array<double, kShotMatchLumaBins> smoothed{};
  double total = 0.0;
  for (double v : hist) {
    total += v;
  }
  if (total <= 0.0) {
    std::array<float, kShotMatchLumaBins> linear{};
    for (std::size_t i = 0; i < kShotMatchLumaBins; ++i) {
      linear[i] = static_cast<float>(i) / static_cast<float>(kShotMatchLumaBins - 1U);
    }
    return linear;
  }

  // Light 5-tap Gaussian blur + small uniform prior prevents step artifacts and flat-CDF spikes.
  static constexpr std::array<double, 5> kKernel = {0.0625, 0.25, 0.375, 0.25, 0.0625};
  const double prior = (total * 0.015) / static_cast<double>(kShotMatchLumaBins);
  double norm = 0.0;
  for (std::size_t i = 0; i < kShotMatchLumaBins; ++i) {
    double acc = 0.0;
    for (std::size_t ki = 0U; ki < kKernel.size(); ++ki) {
      const int idx = std::clamp(static_cast<int>(i) + static_cast<int>(ki) - 2, 0,
                                 static_cast<int>(kShotMatchLumaBins) - 1);
      acc += kKernel[ki] * hist[static_cast<std::size_t>(idx)];
    }
    smoothed[i] = acc + prior;
    norm += smoothed[i];
  }

  std::array<float, kShotMatchLumaBins> cdf{};
  double running = 0.0;
  const double inv_norm = (norm > 0.0) ? (1.0 / norm) : 0.0;
  for (std::size_t i = 0; i < kShotMatchLumaBins; ++i) {
    running += smoothed[i];
    cdf[i] = static_cast<float>(std::clamp(running * inv_norm, 0.0, 1.0));
  }
  cdf[kShotMatchLumaBins - 1U] = 1.0F;
  return cdf;
}

std::array<float, kShotMatchLumaBins> build_luma_transfer_lut(
    const std::array<double, kShotMatchLumaBins>& src_hist,
    const std::array<double, kShotMatchLumaBins>& ref_hist) {
  const auto src_cdf = build_regularized_cdf(src_hist);
  const auto ref_cdf = build_regularized_cdf(ref_hist);

  std::array<float, kShotMatchLumaBins> raw{};
  std::size_t ref_idx = 0U;
  const float inv_last = 1.0F / static_cast<float>(kShotMatchLumaBins - 1U);
  for (std::size_t i = 0; i < kShotMatchLumaBins; ++i) {
    const float target_p = src_cdf[i];
    while (ref_idx + 1U < kShotMatchLumaBins && ref_cdf[ref_idx] < target_p) {
      ++ref_idx;
    }
    if (ref_idx == 0U) {
      raw[i] = 0.0F;
    } else {
      const float p0 = ref_cdf[ref_idx - 1U];
      const float p1 = ref_cdf[ref_idx];
      const float frac =
          (p1 > p0 + 1e-7F) ? std::clamp((target_p - p0) / (p1 - p0), 0.0F, 1.0F) : 0.0F;
      raw[i] = (static_cast<float>(ref_idx - 1U) + frac) * inv_last;
    }
  }

  // Two light smoothing passes eliminate staircase kinks while preserving S-curves & lifted blacks.
  std::array<float, kShotMatchLumaBins> smooth = raw;
  for (int pass = 0; pass < 2; ++pass) {
    std::array<float, kShotMatchLumaBins> next = smooth;
    for (std::size_t i = 1U; i + 1U < kShotMatchLumaBins; ++i) {
      next[i] = 0.25F * smooth[i - 1U] + 0.50F * smooth[i] + 0.25F * smooth[i + 1U];
    }
    smooth = next;
  }

  // Enforce bounded monotonic slope [0.20, 2.80] relative to identity so shadows/noise never blow up.
  const float min_step = 0.20F * inv_last;
  const float max_step = 2.80F * inv_last;
  std::array<float, kShotMatchLumaBins> out = smooth;
  const std::size_t mid = kShotMatchLumaBins / 2U;
  out[mid] = std::clamp(smooth[mid], 0.0F, 1.0F);
  for (std::size_t i = mid + 1U; i < kShotMatchLumaBins; ++i) {
    const float desired = smooth[i] - smooth[i - 1U];
    out[i] = std::clamp(out[i - 1U] + std::clamp(desired, min_step, max_step), 0.0F, 1.0F);
  }
  for (std::size_t i = mid; i > 0U; --i) {
    const float desired = smooth[i] - smooth[i - 1U];
    out[i - 1U] = std::clamp(out[i] - std::clamp(desired, min_step, max_step), 0.0F, 1.0F);
  }
  return out;
}

float sample_luma_transfer(const std::array<float, kShotMatchLumaBins>& lut, float luma) noexcept {
  const float pos = std::clamp(luma, 0.0F, 1.0F) * static_cast<float>(kShotMatchLumaBins - 1U);
  const std::size_t i0 =
      std::min<std::size_t>(kShotMatchLumaBins - 1U, static_cast<std::size_t>(pos));
  const std::size_t i1 = std::min<std::size_t>(kShotMatchLumaBins - 1U, i0 + 1U);
  const float frac = pos - static_cast<float>(i0);
  return lut[i0] + frac * (lut[i1] - lut[i0]);
}

std::array<float, 3> soft_gamut_clamp_linear_rec709(float r, float g, float b) noexcept {
  const std::array<float, 3> non_neg = color_math::gamut_clip_preserve_luma_bt709(
      std::min(r, 100.0F), std::min(g, 100.0F), std::min(b, 100.0F));
  const float peak = std::max({r, g, b});
  if (peak <= 1.0F) {
    return non_neg;
  }
  const float luma = std::clamp(0.2126F * r + 0.7152F * g + 0.0722F * b, 0.0F, 1.0F);
  if (luma < 1.0F && (peak - luma) > 1e-5F) {
    const float t = std::clamp((1.0F - luma) / (peak - luma), 0.0F, 1.0F);
    const float sr = luma + (r - luma) * t;
    const float sg = luma + (g - luma) * t;
    const float sb = luma + (b - luma) * t;
    return color_math::gamut_clip_preserve_luma_bt709(sr, sg, sb);
  }
  return {std::clamp(r, 0.0F, 1.0F), std::clamp(g, 0.0F, 1.0F), std::clamp(b, 0.0F, 1.0F)};
}

std::array<float, 3> evaluate_shot_match_point(const ShotMatchModel& model,
                                               const std::array<float, 3>& lin_in) noexcept {
  const std::array<float, 3> lab_in = linear_rec709_to_oklab(lin_in);
  const float l_matched = sample_luma_transfer(model.luma_lut, lab_in[0]);

  const std::array<float, kShotMatchZones> zw = compute_luma_zone_weights(lab_in[0]);
  float a_matched = 0.0F;
  float b_matched = 0.0F;
  for (std::size_t z = 0; z < kShotMatchZones; ++z) {
    const float za = model.ref_zones[z].mean[0] +
                     (lab_in[1] - model.src_zones[z].mean[0]) * model.zone_scales[z][0];
    const float zb = model.ref_zones[z].mean[1] +
                     (lab_in[2] - model.src_zones[z].mean[1]) * model.zone_scales[z][1];
    a_matched += zw[z] * za;
    b_matched += zw[z] * zb;
  }

  // Gentle highlight-endpoint protection keeps clipped specular white neutral.
  const float hi_guard = 1.0F - smoothstep01(0.96F, 1.0F, l_matched) * 0.65F;
  a_matched *= hi_guard;
  b_matched *= hi_guard;

  const std::array<float, 3> lab_out{
      std::clamp(lab_in[0] + model.strength * (l_matched - lab_in[0]), 0.0F, 1.0F),
      lab_in[1] + model.strength * (a_matched - lab_in[1]),
      lab_in[2] + model.strength * (b_matched - lab_in[2]),
  };
  const std::array<float, 3> lin_out = oklab_to_linear_rec709(lab_out);
  const std::array<float, 3> clamped_lin =
      soft_gamut_clamp_linear_rec709(lin_out[0], lin_out[1], lin_out[2]);
  return {
      color_math::linear_to_srgb(clamped_lin[0]),
      color_math::linear_to_srgb(clamped_lin[1]),
      color_math::linear_to_srgb(clamped_lin[2]),
  };
}

}  // namespace

Expected<ShotMatchResult> fit_shot_match_cube_lut(std::span<const ColorFrameView> src_frames,
                                                  std::span<const ColorFrameView> ref_frames,
                                                  const ShotMatchOptions& options) {
  if (src_frames.empty() || ref_frames.empty()) {
    return ErrorCode::invalid_argument;
  }
  if (options.lut_size < 2U || options.lut_size > 65U) {
    return ErrorCode::invalid_argument;
  }
  for (const auto& f : src_frames) {
    if (!detail::is_valid_frame(f)) {
      return ErrorCode::invalid_argument;
    }
  }
  for (const auto& f : ref_frames) {
    if (!detail::is_valid_frame(f)) {
      return ErrorCode::invalid_argument;
    }
  }

  const float strength = std::clamp(options.strength, 0.0F, 1.0F);
  const OklabZoneProfile src_profile = collect_oklab_zone_profile(src_frames);
  const OklabZoneProfile ref_profile = collect_oklab_zone_profile(ref_frames);

  ShotMatchModel model{};
  model.luma_lut = build_luma_transfer_lut(src_profile.luma_hist, ref_profile.luma_hist);
  model.src_zones = src_profile.zones;
  model.ref_zones = ref_profile.zones;
  model.strength = strength;
  for (std::size_t z = 0; z < kShotMatchZones; ++z) {
    for (std::size_t c = 0; c < 2U; ++c) {
      const float num = ref_profile.zones[z].stddev[c] + 0.02F;
      const float den = src_profile.zones[z].stddev[c] + 0.02F;
      model.zone_scales[z][c] = std::clamp(num / den, 0.35F, 2.20F);
    }
  }

  const std::uint32_t n = options.lut_size;
  const float inv_n = 1.0F / static_cast<float>(n - 1U);
  const std::size_t total_entries =
      static_cast<std::size_t>(n) * static_cast<std::size_t>(n) * static_cast<std::size_t>(n);

  std::string cube_text;
  cube_text.reserve(128U + total_entries * 28U);
  cube_text += "TITLE \"";
  cube_text += options.title.empty() ? "YACut Shot Match" : options.title;
  cube_text += "\"\nLUT_3D_SIZE ";
  cube_text += std::to_string(n);
  cube_text += "\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n";

  // Precompute 1D grid sRGB -> linear once instead of N^3 redundant srgb_to_linear calls.
  std::array<float, 65> grid_lin{};
  for (std::uint32_t i = 0; i < n; ++i) {
    grid_lin[i] = color_math::srgb_to_linear(static_cast<float>(i) * inv_n);
  }

  // Adobe .cube order: B slowest, G middle, R fastest.
  char line_buf[64];
  for (std::uint32_t bi = 0; bi < n; ++bi) {
    const float b_lin = grid_lin[bi];
    for (std::uint32_t gi = 0; gi < n; ++gi) {
      const float g_lin = grid_lin[gi];
      for (std::uint32_t ri = 0; ri < n; ++ri) {
        const std::array<float, 3> out = evaluate_shot_match_point(model, {grid_lin[ri], g_lin, b_lin});
        const int len = std::snprintf(line_buf, sizeof(line_buf), "%.6f %.6f %.6f\n",
                                      static_cast<double>(out[0]), static_cast<double>(out[1]),
                                      static_cast<double>(out[2]));
        if (len > 0) {
          cube_text.append(line_buf, static_cast<std::size_t>(len));
        }
      }
    }
  }

  ShotMatchResult res{};
  res.cube_text = std::move(cube_text);
  res.src_stats = src_profile.global;
  res.ref_stats = ref_profile.global;
  res.lut_size = n;
  res.strength = strength;
  return res;
}

Status write_cube_lut_file(std::string_view output_path, std::string_view cube_text) {
  if (output_path.empty() || cube_text.empty()) {
    return ErrorCode::invalid_argument;
  }
  const auto* ptr = reinterpret_cast<const std::uint8_t*>(cube_text.data());
  return atomic_write_file(output_path, std::span<const std::uint8_t>(ptr, cube_text.size()));
}

}  // namespace yacut::core
