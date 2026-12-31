// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/color_analysis.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

#include "yacut/core/color_math.hpp"
#include "yacut/core/platform/atomic_file.hpp"

namespace yacut::core {
namespace {

constexpr std::size_t kFineHistBins = 1024U;
constexpr std::size_t kCutHistBins = 64U;
constexpr float kTargetMidtoneSrgb = 0.461F;  // linear_to_srgb(0.18)

const std::array<float, 256>& srgb_u8_to_linear_lut() noexcept {
  static const std::array<float, 256> kLut = []() {
    std::array<float, 256> table{};
    for (std::size_t i = 0; i < 256U; ++i) {
      table[i] = color_math::srgb_to_linear(static_cast<float>(i) / 255.0F);
    }
    return table;
  }();
  return kLut;
}

bool is_valid_frame(const ColorFrameView& f) noexcept {
  return f.bgra != nullptr && f.width > 0U && f.height > 0U &&
         f.stride >= f.width * 4U;
}

std::uint32_t compute_sample_step(std::uint32_t width, std::uint32_t height) noexcept {
  const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
  if (pixels <= 160000ULL) {
    return 1U;
  }
  if (pixels <= 640000ULL) {
    return 2U;
  }
  if (pixels <= 2500000ULL) {
    return 3U;
  }
  return 4U;
}

float quantile_from_hist(const std::array<std::uint64_t, kFineHistBins>& hist,
                         std::uint64_t total, double q) noexcept {
  if (total == 0ULL) {
    return 0.0F;
  }
  const double target = std::clamp(q, 0.0, 1.0) * static_cast<double>(total);
  std::uint64_t accum = 0ULL;
  for (std::size_t i = 0; i < kFineHistBins; ++i) {
    accum += hist[i];
    if (static_cast<double>(accum) >= target) {
      const double bin_prev = static_cast<double>(accum - hist[i]);
      const double frac = (hist[i] > 0ULL)
                              ? std::clamp((target - bin_prev) / static_cast<double>(hist[i]), 0.0, 1.0)
                              : 0.5;
      const double pos = (static_cast<double>(i) + frac) / static_cast<double>(kFineHistBins);
      return static_cast<float>(std::clamp(pos, 0.0, 1.0));
    }
  }
  return 1.0F;
}

SuggestedLevels derive_suggested_levels(float lin_p005, float lin_p50, float lin_p995,
                                        const std::array<float, 3>& wb_gain) noexcept {
  SuggestedLevels lvl{};
  lvl.wb_gain = wb_gain;
  lvl.out_black = 0.0F;
  lvl.out_white = 1.0F;

  const float s_black = color_math::linear_to_srgb(std::clamp(lin_p005, 0.0F, 1.0F));
  const float s_mid = color_math::linear_to_srgb(std::clamp(lin_p50, 0.0F, 1.0F));
  const float s_white = color_math::linear_to_srgb(std::clamp(lin_p995, 0.0F, 1.0F));

  // Leave a small 10% shadow margin and 5% highlight headroom so blacks aren't crushed.
  lvl.in_black = std::clamp(s_black * 0.90F, 0.0F, 0.45F);
  const float min_white = std::min(std::max(lvl.in_black + 0.10F, 0.20F), 1.0F);
  lvl.in_white = std::clamp(s_white + (1.0F - s_white) * 0.05F, min_white, 1.0F);

  const float span = std::max(lvl.in_white - lvl.in_black, 1e-4F);
  const float norm_mid = std::clamp((s_mid - lvl.in_black) / span, 0.03F, 0.97F);
  // Levels midtone mapping: out = pow(x, 1.0 / gamma) => gamma > 1 brightens, gamma < 1 darkens.
  const float raw_gamma = std::log(norm_mid) / std::log(kTargetMidtoneSrgb);
  lvl.gamma = std::isfinite(raw_gamma) ? std::clamp(raw_gamma, 0.50F, 2.20F) : 1.0F;
  return lvl;
}

std::array<float, 3> compute_wb_gain_from_sums(double sum_r, double sum_g, double sum_b,
                                               std::uint64_t count) noexcept {
  if (count == 0ULL) {
    return {1.0F, 1.0F, 1.0F};
  }
  const double mr = sum_r / static_cast<double>(count);
  const double mg = sum_g / static_cast<double>(count);
  const double mb = sum_b / static_cast<double>(count);
  const double avg = (mr + mg + mb) / 3.0;
  if (avg < 0.005) {
    return {1.0F, 1.0F, 1.0F};
  }

  double gr = avg / std::max(mr, 1e-4);
  double gg = avg / std::max(mg, 1e-4);
  double gb = avg / std::max(mb, 1e-4);

  // Clamp individual gains to prevent extreme color shifts on monochrome scenes.
  gr = std::clamp(gr, 0.5, 2.0);
  gg = std::clamp(gg, 0.5, 2.0);
  gb = std::clamp(gb, 0.5, 2.0);

  // Normalize so Rec.709 luminance gain is 1.0 (decouples WB from exposure).
  const double luma_gain = 0.2126 * gr + 0.7152 * gg + 0.0722 * gb;
  if (luma_gain > 1e-5) {
    gr /= luma_gain;
    gg /= luma_gain;
    gb /= luma_gain;
  }
  return {static_cast<float>(gr), static_cast<float>(gg), static_cast<float>(gb)};
}

float median3(float a, float b, float c) noexcept {
  if (a > b) std::swap(a, b);
  if (b > c) std::swap(b, c);
  if (a > b) std::swap(a, b);
  return b;
}

std::vector<float> smooth_segment_scalar(const std::vector<float>& raw, int radius) {
  const std::size_t n = raw.size();
  if (n <= 1U || radius <= 0) {
    return raw;
  }

  // Step 1: 3-point median filter to reject single-frame flashes/outliers.
  std::vector<float> despiked = raw;
  if (n >= 3U) {
    for (std::size_t i = 1; i + 1U < n; ++i) {
      despiked[i] = median3(raw[i - 1U], raw[i], raw[i + 1U]);
    }
  }

  // Step 2: Zero-phase Gaussian-weighted moving average strictly within segment.
  const float sigma = std::max(static_cast<float>(radius) * 0.65F, 0.5F);
  const float inv_2sigma2 = 1.0F / (2.0F * sigma * sigma);
  std::vector<float> out(n, 0.0F);
  for (std::size_t i = 0; i < n; ++i) {
    const std::size_t lo = (i > static_cast<std::size_t>(radius)) ? (i - static_cast<std::size_t>(radius)) : 0U;
    const std::size_t hi = std::min(n - 1U, i + static_cast<std::size_t>(radius));
    double w_sum = 0.0;
    double v_sum = 0.0;
    for (std::size_t j = lo; j <= hi; ++j) {
      const float d = static_cast<float>(static_cast<std::int64_t>(j) - static_cast<std::int64_t>(i));
      const double w = std::exp(static_cast<double>(-d * d * inv_2sigma2));
      w_sum += w;
      v_sum += w * static_cast<double>(despiked[j]);
    }
    out[i] = (w_sum > 0.0) ? static_cast<float>(v_sum / w_sum) : despiked[i];
  }
  return out;
}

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
  const auto& lut = srgb_u8_to_linear_lut();
  double sum[3] = {0.0, 0.0, 0.0};
  double sum_sq[3] = {0.0, 0.0, 0.0};
  std::array<double, kShotMatchZones> zone_w{};
  std::array<std::array<double, 2>, kShotMatchZones> zone_sum{};
  std::array<std::array<double, 2>, kShotMatchZones> zone_sum_sq{};
  OklabZoneProfile profile{};
  std::uint64_t count = 0ULL;

  for (const auto& frame : frames) {
    if (!is_valid_frame(frame)) {
      continue;
    }
    const std::uint32_t step = compute_sample_step(frame.width, frame.height);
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
      const float frac = (p1 > p0 + 1e-7F) ? std::clamp((target_p - p0) / (p1 - p0), 0.0F, 1.0F)
                                           : 0.0F;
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
  const std::size_t i0 = std::min<std::size_t>(kShotMatchLumaBins - 1U, static_cast<std::size_t>(pos));
  const std::size_t i1 = std::min<std::size_t>(kShotMatchLumaBins - 1U, i0 + 1U);
  const float frac = pos - static_cast<float>(i0);
  return lut[i0] + frac * (lut[i1] - lut[i0]);
}

std::array<float, 3> soft_gamut_clamp_linear_rec709(float r, float g, float b) noexcept {
  // First pull any negative channels back into gamut while preserving luminance.
  const std::array<float, 3> non_neg = color_math::gamut_clip_preserve_luma_bt709(
      std::min(r, 100.0F), std::min(g, 100.0F), std::min(b, 100.0F));
  // Wait: gamut_clip_preserve_luma_bt709 clamps upper bound to 1.0. To keep smooth highlight
  // roll-off before upper clamp when peak > 1.0, apply a gentle soft knee above 0.92.
  const float peak = std::max({r, g, b});
  if (peak <= 1.0F) {
    return non_neg;
  }
  const float luma = std::clamp(0.2126F * r + 0.7152F * g + 0.0722F * b, 0.0F, 1.0F);
  // Desaturate toward luma enough to bring peak to 1.0 while keeping hue/luma smooth.
  if (luma < 1.0F && (peak - luma) > 1e-5F) {
    const float t = std::clamp((1.0F - luma) / (peak - luma), 0.0F, 1.0F);
    const float sr = luma + (r - luma) * t;
    const float sg = luma + (g - luma) * t;
    const float sb = luma + (b - luma) * t;
    return color_math::gamut_clip_preserve_luma_bt709(sr, sg, sb);
  }
  return {std::clamp(r, 0.0F, 1.0F), std::clamp(g, 0.0F, 1.0F), std::clamp(b, 0.0F, 1.0F)};
}

}  // namespace

// ---- Perceptual Shaper & Oklab ---------------------------------------------

float acescct_encode(float lin) noexcept { return color_math::acescct_encode(lin); }

float acescct_decode(float log_v) noexcept { return color_math::acescct_decode(log_v); }

std::array<float, 3> acescct_encode_rgb(const std::array<float, 3>& lin_rgb) noexcept {
  return {
      color_math::acescct_encode(lin_rgb[0]),
      color_math::acescct_encode(lin_rgb[1]),
      color_math::acescct_encode(lin_rgb[2]),
  };
}

std::array<float, 3> acescct_decode_rgb(const std::array<float, 3>& log_rgb) noexcept {
  return {
      color_math::acescct_decode(log_rgb[0]),
      color_math::acescct_decode(log_rgb[1]),
      color_math::acescct_decode(log_rgb[2]),
  };
}

std::array<float, 3> linear_rec709_to_oklab(const std::array<float, 3>& linear_rgb) noexcept {
  const float r = linear_rgb[0];
  const float g = linear_rgb[1];
  const float b = linear_rgb[2];

  const float l = 0.4122214708F * r + 0.5363325363F * g + 0.0514459929F * b;
  const float m = 0.2119034982F * r + 0.6806995451F * g + 0.1073969566F * b;
  const float s = 0.0883024619F * r + 0.2817188376F * g + 0.6299787005F * b;

  const float l_ = std::cbrt(l);
  const float m_ = std::cbrt(m);
  const float s_ = std::cbrt(s);

  return {
      0.2104542553F * l_ + 0.7936177850F * m_ - 0.0040720468F * s_,
      1.9779984951F * l_ - 2.4285922050F * m_ + 0.4505937099F * s_,
      0.0259040371F * l_ + 0.7827717662F * m_ - 0.8086757660F * s_,
  };
}

std::array<float, 3> oklab_to_linear_rec709(const std::array<float, 3>& lab) noexcept {
  const float L = lab[0];
  const float a = lab[1];
  const float b = lab[2];

  const float l_ = L + 0.3963377774F * a + 0.2158037573F * b;
  const float m_ = L - 0.1055613458F * a - 0.0638541728F * b;
  const float s_ = L - 0.0894841775F * a - 1.2914855480F * b;

  const float l = l_ * l_ * l_;
  const float m = m_ * m_ * m_;
  const float s = s_ * s_ * s_;

  return {
      +4.0767416621F * l - 3.3077115913F * m + 0.2309699292F * s,
      -1.2684380046F * l + 2.6097574011F * m - 0.3413193965F * s,
      -0.0041960863F * l - 0.7034186147F * m + 1.7076147010F * s,
  };
}

// ---- Exposure & White Balance Analysis -------------------------------------

Expected<ExposureAnalysisResult> analyze_exposure_and_wb(
    std::span<const ColorFrameView> frames) {
  if (frames.empty()) {
    return ErrorCode::invalid_argument;
  }

  const auto& lut = srgb_u8_to_linear_lut();
  ExposureAnalysisResult result{};
  result.frames.reserve(frames.size());

  std::array<std::uint64_t, kFineHistBins> global_hist{};
  std::uint64_t global_pixels = 0ULL;
  double global_wb_r = 0.0;
  double global_wb_g = 0.0;
  double global_wb_b = 0.0;
  std::uint64_t global_wb_count = 0ULL;
  double global_all_r = 0.0;
  double global_all_g = 0.0;
  double global_all_b = 0.0;

  for (const auto& frame : frames) {
    if (!is_valid_frame(frame)) {
      return ErrorCode::invalid_argument;
    }

    std::array<std::uint64_t, kFineHistBins> fine_hist{};
    std::array<std::uint64_t, kCutHistBins> cut_hist{};
    std::uint64_t frame_pixels = 0ULL;
    double sum_log_luma = 0.0;

    double wb_r = 0.0;
    double wb_g = 0.0;
    double wb_b = 0.0;
    std::uint64_t wb_count = 0ULL;
    double all_r = 0.0;
    double all_g = 0.0;
    double all_b = 0.0;

    const std::uint32_t step = compute_sample_step(frame.width, frame.height);
    for (std::uint32_t y = 0; y < frame.height; y += step) {
      const std::uint8_t* row = frame.bgra + static_cast<std::size_t>(y) * frame.stride;
      for (std::uint32_t x = 0; x < frame.width; x += step) {
        const std::uint8_t* px = row + static_cast<std::size_t>(x) * 4U;
        const float r = lut[px[2]];
        const float g = lut[px[1]];
        const float b = lut[px[0]];

        const float y_lin = 0.2126F * r + 0.7152F * g + 0.0722F * b;
        const float y_log = std::clamp(acescct_encode(y_lin), 0.0F, 1.0F);
        sum_log_luma += static_cast<double>(y_log);

        const std::size_t fine_bin = std::min<std::size_t>(
            static_cast<std::size_t>(y_log * static_cast<float>(kFineHistBins)),
            kFineHistBins - 1U);
        const std::size_t cut_bin = std::min<std::size_t>(
            static_cast<std::size_t>(y_log * static_cast<float>(kCutHistBins)),
            kCutHistBins - 1U);
        ++fine_hist[fine_bin];
        ++cut_hist[cut_bin];
        ++global_hist[fine_bin];
        ++frame_pixels;

        all_r += static_cast<double>(r);
        all_g += static_cast<double>(g);
        all_b += static_cast<double>(b);

        // Exclude near-black noise floor and clipped highlights from WB estimation.
        if (y_lin > 0.01F && r < 0.98F && g < 0.98F && b < 0.98F) {
          wb_r += static_cast<double>(r);
          wb_g += static_cast<double>(g);
          wb_b += static_cast<double>(b);
          ++wb_count;
        }
      }
    }

    if (frame_pixels == 0ULL) {
      return ErrorCode::invalid_argument;
    }

    global_pixels += frame_pixels;
    global_wb_r += wb_r;
    global_wb_g += wb_g;
    global_wb_b += wb_b;
    global_wb_count += wb_count;
    global_all_r += all_r;
    global_all_g += all_g;
    global_all_b += all_b;

    FrameExposureMetrics fm{};
    fm.timestamp_ms = frame.timestamp_ms;
    fm.log_luma_p005 = quantile_from_hist(fine_hist, frame_pixels, 0.005);
    fm.log_luma_p50 = quantile_from_hist(fine_hist, frame_pixels, 0.50);
    fm.log_luma_p995 = quantile_from_hist(fine_hist, frame_pixels, 0.995);
    fm.linear_luma_p005 = std::max(0.0F, acescct_decode(fm.log_luma_p005));
    fm.linear_luma_p50 = std::max(0.0F, acescct_decode(fm.log_luma_p50));
    fm.linear_luma_p995 = std::max(0.0F, acescct_decode(fm.log_luma_p995));
    fm.mean_log_luma = static_cast<float>(sum_log_luma / static_cast<double>(frame_pixels));

    if (wb_count >= frame_pixels / 20ULL && wb_count > 0ULL) {
      fm.wb_gain = compute_wb_gain_from_sums(wb_r, wb_g, wb_b, wb_count);
    } else {
      fm.wb_gain = compute_wb_gain_from_sums(all_r, all_g, all_b, frame_pixels);
    }
    fm.suggested_levels = derive_suggested_levels(fm.linear_luma_p005, fm.linear_luma_p50,
                                                  fm.linear_luma_p995, fm.wb_gain);

    const float inv_px = 1.0F / static_cast<float>(frame_pixels);
    for (std::size_t b = 0; b < kCutHistBins; ++b) {
      fm.luma_hist[b] = static_cast<float>(cut_hist[b]) * inv_px;
    }
    result.frames.push_back(fm);
  }

  result.log_luma_p005 = quantile_from_hist(global_hist, global_pixels, 0.005);
  result.log_luma_p50 = quantile_from_hist(global_hist, global_pixels, 0.50);
  result.log_luma_p995 = quantile_from_hist(global_hist, global_pixels, 0.995);
  result.linear_luma_p005 = std::max(0.0F, acescct_decode(result.log_luma_p005));
  result.linear_luma_p50 = std::max(0.0F, acescct_decode(result.log_luma_p50));
  result.linear_luma_p995 = std::max(0.0F, acescct_decode(result.log_luma_p995));

  const std::array<float, 3> global_wb =
      (global_wb_count >= global_pixels / 20ULL && global_wb_count > 0ULL)
          ? compute_wb_gain_from_sums(global_wb_r, global_wb_g, global_wb_b, global_wb_count)
          : compute_wb_gain_from_sums(global_all_r, global_all_g, global_all_b, global_pixels);

  result.suggested_levels = derive_suggested_levels(
      result.linear_luma_p005, result.linear_luma_p50, result.linear_luma_p995, global_wb);
  return result;
}

// ---- 2-Pass Anti-Flicker Temporal Smoothing --------------------------------

LevelsKeyframes smooth_levels_keyframes(std::span<const FrameExposureMetrics> frames,
                                        const KeyframeSmoothingOptions& options) {
  LevelsKeyframes out{};
  if (frames.empty()) {
    return out;
  }

  const float cut_threshold = std::clamp(options.cut_threshold, 0.01F, 1.0F);
  const int radius = std::max(options.smoothing_radius, 0);

  auto frame_delta_score = [&](std::size_t a, std::size_t b) noexcept -> float {
    float hist_l1 = 0.0F;
    for (std::size_t bin = 0; bin < kCutHistBins; ++bin) {
      hist_l1 += std::fabs(frames[b].luma_hist[bin] - frames[a].luma_hist[bin]);
    }
    const float hist_delta = 0.5F * hist_l1;  // normalized to [0, 1]
    const float luma_delta = std::fabs(frames[b].mean_log_luma - frames[a].mean_log_luma);
    return std::max(hist_delta, luma_delta * 1.5F);
  };

  // Pass 1: Detect scene cuts between consecutive frames (ignoring 1-frame flash outliers
  // where frame i+1 returns close to frame i-1).
  std::vector<std::size_t> seg_starts;
  seg_starts.push_back(0U);
  for (std::size_t i = 1; i < frames.size(); ++i) {
    const float score = frame_delta_score(i - 1U, i);
    if (score >= cut_threshold) {
      const bool is_single_frame_flash =
          (i + 1U < frames.size()) && (frame_delta_score(i - 1U, i + 1U) < cut_threshold);
      if (is_single_frame_flash) {
        // Skip the flash frame and the return transition at i+1; Pass 2 median filter removes it.
        ++i;
        continue;
      }
      seg_starts.push_back(i);
      out.scene_cuts_ms.push_back(frames[i].timestamp_ms);
    }
  }
  seg_starts.push_back(frames.size());

  // Pass 2: Smooth each shot segment independently (zero bleeding across cuts).
  out.in_black.reserve(frames.size());
  out.in_white.reserve(frames.size());
  out.gamma.reserve(frames.size());
  out.wb_gain.reserve(frames.size());

  for (std::size_t s = 0; s + 1U < seg_starts.size(); ++s) {
    const std::size_t beg = seg_starts[s];
    const std::size_t end = seg_starts[s + 1U];
    const std::size_t len = end - beg;

    std::vector<float> raw_black(len);
    std::vector<float> raw_white(len);
    std::vector<float> raw_gamma(len);
    std::vector<float> raw_wb_r(len);
    std::vector<float> raw_wb_g(len);
    std::vector<float> raw_wb_b(len);

    for (std::size_t k = 0; k < len; ++k) {
      const SuggestedLevels& sl = frames[beg + k].suggested_levels;
      raw_black[k] = sl.in_black;
      raw_white[k] = sl.in_white;
      raw_gamma[k] = sl.gamma;
      raw_wb_r[k] = sl.wb_gain[0];
      raw_wb_g[k] = sl.wb_gain[1];
      raw_wb_b[k] = sl.wb_gain[2];
    }

    const std::vector<float> sm_black = smooth_segment_scalar(raw_black, radius);
    const std::vector<float> sm_white = smooth_segment_scalar(raw_white, radius);
    const std::vector<float> sm_gamma = smooth_segment_scalar(raw_gamma, radius);
    const std::vector<float> sm_wb_r = smooth_segment_scalar(raw_wb_r, radius);
    const std::vector<float> sm_wb_g = smooth_segment_scalar(raw_wb_g, radius);
    const std::vector<float> sm_wb_b = smooth_segment_scalar(raw_wb_b, radius);

    for (std::size_t k = 0; k < len; ++k) {
      const std::int64_t t = frames[beg + k].timestamp_ms;
      const float in_b = std::clamp(sm_black[k], 0.0F, 0.45F);
      const float in_w = std::clamp(sm_white[k], std::min(in_b + 0.05F, 1.0F), 1.0F);
      const float gam = std::clamp(sm_gamma[k], 0.50F, 2.20F);
      out.in_black.push_back(ScalarKeyframe{t, in_b});
      out.in_white.push_back(ScalarKeyframe{t, in_w});
      out.gamma.push_back(ScalarKeyframe{t, gam});
      out.wb_gain.push_back(Vec3Keyframe{t, {sm_wb_r[k], sm_wb_g[k], sm_wb_b[k]}});
    }
  }
  return out;
}

// ---- Chroma Key Background Auto-Sampler ------------------------------------

Expected<ChromaKeyAnalysisResult> analyze_chroma_key(std::span<const ColorFrameView> frames) {
  if (frames.empty()) {
    return ErrorCode::invalid_argument;
  }

  constexpr int kGrid = 32;
  struct SamplePx {
    float r, g, b;
    float cb, cr;
    float chroma;
  };
  std::vector<SamplePx> border_samples;

  for (const auto& frame : frames) {
    if (!is_valid_frame(frame)) {
      return ErrorCode::invalid_argument;
    }
    const std::uint32_t step = compute_sample_step(frame.width, frame.height);
    const std::uint32_t margin_x = std::max<std::uint32_t>(1U, frame.width / 8U);
    const std::uint32_t margin_y = std::max<std::uint32_t>(1U, frame.height / 8U);

    for (std::uint32_t y = 0; y < frame.height; y += step) {
      const bool in_y_border = (y < margin_y) || (y >= frame.height - margin_y);
      const std::uint8_t* row = frame.bgra + static_cast<std::size_t>(y) * frame.stride;
      for (std::uint32_t x = 0; x < frame.width; x += step) {
        if (!in_y_border && x >= margin_x && x < frame.width - margin_x) {
          continue;
        }
        const std::uint8_t* px = row + static_cast<std::size_t>(x) * 4U;
        const float r = static_cast<float>(px[2]) / 255.0F;
        const float g = static_cast<float>(px[1]) / 255.0F;
        const float b = static_cast<float>(px[0]) / 255.0F;
        const float cb = -0.1146F * r - 0.3854F * g + 0.5000F * b;
        const float cr = 0.5000F * r - 0.4542F * g - 0.0458F * b;
        const float chroma = std::hypot(cb, cr);
        border_samples.push_back(SamplePx{r, g, b, cb, cr, chroma});
      }
    }
  }

  if (border_samples.empty()) {
    return ErrorCode::invalid_argument;
  }

  // Build 2D CbCr weighted histogram; prefer saturated pixels (chroma > 0.08).
  std::array<float, static_cast<std::size_t>(kGrid * kGrid)> sat_hist{};
  std::array<float, static_cast<std::size_t>(kGrid * kGrid)> all_hist{};
  std::size_t sat_count = 0U;

  auto to_bin = [](float v) noexcept -> int {
    const float u = std::clamp(v + 0.5F, 0.0F, 0.9999F);
    return std::clamp(static_cast<int>(u * static_cast<float>(kGrid)), 0, kGrid - 1);
  };

  for (const auto& sp : border_samples) {
    const int bx = to_bin(sp.cb);
    const int by = to_bin(sp.cr);
    const std::size_t idx =
        static_cast<std::size_t>(by) * static_cast<std::size_t>(kGrid) +
        static_cast<std::size_t>(bx);
    all_hist[idx] += 1.0F;
    if (sp.chroma > 0.08F) {
      sat_hist[idx] += (0.5F + sp.chroma * 4.0F);
      ++sat_count;
    }
  }

  const bool use_sat = (sat_count >= border_samples.size() / 20U && sat_count > 0U);
  const auto& active_hist = use_sat ? sat_hist : all_hist;

  // Find peak 3x3 neighborhood in CbCr histogram.
  int best_bx = kGrid / 2;
  int best_by = kGrid / 2;
  float best_score = -1.0F;
  for (int by = 0; by < kGrid; ++by) {
    for (int bx = 0; bx < kGrid; ++bx) {
      float score = 0.0F;
      for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
          const int nx = bx + dx;
          const int ny = by + dy;
          if (nx >= 0 && nx < kGrid && ny >= 0 && ny < kGrid) {
            const float w = (dx == 0 && dy == 0) ? 2.0F : 1.0F;
            const std::size_t nidx =
                static_cast<std::size_t>(ny) * static_cast<std::size_t>(kGrid) +
                static_cast<std::size_t>(nx);
            score += w * active_hist[nidx];
          }
        }
      }
      if (score > best_score) {
        best_score = score;
        best_bx = bx;
        best_by = by;
      }
    }
  }

  const float peak_cb = (static_cast<float>(best_bx) + 0.5F) / static_cast<float>(kGrid) - 0.5F;
  const float peak_cr = (static_cast<float>(best_by) + 0.5F) / static_cast<float>(kGrid) - 0.5F;

  // Collect samples belonging to the dominant chroma cluster.
  constexpr float kClusterRadius = 0.14F;
  double sum_r = 0.0;
  double sum_g = 0.0;
  double sum_b = 0.0;
  double sum_cb = 0.0;
  double sum_cr = 0.0;
  std::size_t cluster_count = 0U;

  for (const auto& sp : border_samples) {
    if (std::hypot(sp.cb - peak_cb, sp.cr - peak_cr) <= kClusterRadius) {
      sum_r += static_cast<double>(sp.r);
      sum_g += static_cast<double>(sp.g);
      sum_b += static_cast<double>(sp.b);
      sum_cb += static_cast<double>(sp.cb);
      sum_cr += static_cast<double>(sp.cr);
      ++cluster_count;
    }
  }

  if (cluster_count == 0U) {
    for (const auto& sp : border_samples) {
      sum_r += static_cast<double>(sp.r);
      sum_g += static_cast<double>(sp.g);
      sum_b += static_cast<double>(sp.b);
      sum_cb += static_cast<double>(sp.cb);
      sum_cr += static_cast<double>(sp.cr);
    }
    cluster_count = border_samples.size();
  }

  const double inv_c = 1.0 / static_cast<double>(cluster_count);
  const float key_r = static_cast<float>(std::clamp(sum_r * inv_c, 0.0, 1.0));
  const float key_g = static_cast<float>(std::clamp(sum_g * inv_c, 0.0, 1.0));
  const float key_b = static_cast<float>(std::clamp(sum_b * inv_c, 0.0, 1.0));
  const float mean_cb = static_cast<float>(sum_cb * inv_c);
  const float mean_cr = static_cast<float>(sum_cr * inv_c);

  double sum_dist2 = 0.0;
  for (const auto& sp : border_samples) {
    if (std::hypot(sp.cb - peak_cb, sp.cr - peak_cr) <= kClusterRadius) {
      const double dcb = static_cast<double>(sp.cb - mean_cb);
      const double dcr = static_cast<double>(sp.cr - mean_cr);
      sum_dist2 += dcb * dcb + dcr * dcr;
    }
  }
  const float bg_std = static_cast<float>(std::sqrt(sum_dist2 * inv_c));
  const float key_chroma = std::hypot(mean_cb, mean_cr);
  const float coverage =
      static_cast<float>(cluster_count) / static_cast<float>(border_samples.size());

  ChromaKeyAnalysisResult out{};
  out.suggested_chroma_key.key_color = {key_r, key_g, key_b};
  out.bg_chroma_std = bg_std;

  if (key_g > key_r * 1.15F && key_g > key_b * 1.15F) {
    out.detected_screen = "green";
  } else if (key_b > key_r * 1.15F && key_b > key_g * 1.05F) {
    out.detected_screen = "blue";
  } else {
    out.detected_screen = "custom";
  }

  out.suggested_chroma_key.similarity = std::clamp(0.12F + 3.2F * bg_std, 0.10F, 0.55F);
  out.suggested_chroma_key.smoothness = std::clamp(0.04F + 1.2F * bg_std, 0.04F, 0.25F);
  out.suggested_chroma_key.despill =
      (out.detected_screen == "green" || out.detected_screen == "blue")
          ? std::clamp(0.45F + key_chroma * 0.80F, 0.45F, 0.85F)
          : 0.35F;

  const float sat_score = std::clamp(key_chroma / 0.22F, 0.0F, 1.0F);
  const float cov_score = std::clamp(coverage / 0.60F, 0.0F, 1.0F);
  const float tight_score = std::clamp(1.0F - bg_std / 0.18F, 0.1F, 1.0F);
  out.confidence = std::clamp(sat_score * 0.45F + cov_score * 0.35F + tight_score * 0.20F, 0.0F, 1.0F);
  return out;
}

// ---- Shot Match 3D LUT Fitting (.cube) -------------------------------------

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
    if (!is_valid_frame(f)) {
      return ErrorCode::invalid_argument;
    }
  }
  for (const auto& f : ref_frames) {
    if (!is_valid_frame(f)) {
      return ErrorCode::invalid_argument;
    }
  }

  const float strength = std::clamp(options.strength, 0.0F, 1.0F);
  const OklabZoneProfile src_profile = collect_oklab_zone_profile(src_frames);
  const OklabZoneProfile ref_profile = collect_oklab_zone_profile(ref_frames);

  // 1) Luminance L: regularized monotonic 1D CDF transfer (captures S-curves & lifted blacks).
  const auto luma_lut = build_luma_transfer_lut(src_profile.luma_hist, ref_profile.luma_hist);

  // 2) Chroma (a, b): 3-zone (Shadows / Midtones / Highlights) regularized Oklab statistics
  //    capture split-toning (e.g. cool shadows + warm highlights) while preserving hue continuity.
  std::array<std::array<float, 2>, kShotMatchZones> zone_scales{};
  for (std::size_t z = 0; z < kShotMatchZones; ++z) {
    for (std::size_t c = 0; c < 2U; ++c) {
      const float num = ref_profile.zones[z].stddev[c] + 0.02F;
      const float den = src_profile.zones[z].stddev[c] + 0.02F;
      zone_scales[z][c] = std::clamp(num / den, 0.35F, 2.20F);
    }
  }

  std::ostringstream oss;
  oss.imbue(std::locale::classic());
  oss << "TITLE \"" << (options.title.empty() ? "YACut Shot Match" : options.title) << "\"\n";
  oss << "LUT_3D_SIZE " << options.lut_size << "\n";
  oss << "DOMAIN_MIN 0.0 0.0 0.0\n";
  oss << "DOMAIN_MAX 1.0 1.0 1.0\n";
  oss << std::fixed << std::setprecision(6);

  const std::uint32_t n = options.lut_size;
  const float inv_n = 1.0F / static_cast<float>(n - 1U);

  // Adobe .cube order: B slowest, G middle, R fastest.
  for (std::uint32_t bi = 0; bi < n; ++bi) {
    const float b_srgb = static_cast<float>(bi) * inv_n;
    const float b_lin = color_math::srgb_to_linear(b_srgb);
    for (std::uint32_t gi = 0; gi < n; ++gi) {
      const float g_srgb = static_cast<float>(gi) * inv_n;
      const float g_lin = color_math::srgb_to_linear(g_srgb);
      for (std::uint32_t ri = 0; ri < n; ++ri) {
        const float r_srgb = static_cast<float>(ri) * inv_n;
        const float r_lin = color_math::srgb_to_linear(r_srgb);

        const std::array<float, 3> lab_in = linear_rec709_to_oklab({r_lin, g_lin, b_lin});
        const float l_matched = sample_luma_transfer(luma_lut, lab_in[0]);

        const std::array<float, kShotMatchZones> zw = compute_luma_zone_weights(lab_in[0]);
        float a_matched = 0.0F;
        float b_matched = 0.0F;
        for (std::size_t z = 0; z < kShotMatchZones; ++z) {
          const float za = ref_profile.zones[z].mean[0] +
                           (lab_in[1] - src_profile.zones[z].mean[0]) * zone_scales[z][0];
          const float zb = ref_profile.zones[z].mean[1] +
                           (lab_in[2] - src_profile.zones[z].mean[1]) * zone_scales[z][1];
          a_matched += zw[z] * za;
          b_matched += zw[z] * zb;
        }

        // Gentle highlight-endpoint protection keeps clipped specular white neutral.
        const float hi_guard = 1.0F - smoothstep01(0.96F, 1.0F, l_matched) * 0.65F;
        a_matched *= hi_guard;
        b_matched *= hi_guard;

        std::array<float, 3> lab_out{};
        lab_out[0] = std::clamp(lab_in[0] + strength * (l_matched - lab_in[0]), 0.0F, 1.0F);
        lab_out[1] = lab_in[1] + strength * (a_matched - lab_in[1]);
        lab_out[2] = lab_in[2] + strength * (b_matched - lab_in[2]);

        const std::array<float, 3> lin_out = oklab_to_linear_rec709(lab_out);
        const std::array<float, 3> clamped_lin =
            soft_gamut_clamp_linear_rec709(lin_out[0], lin_out[1], lin_out[2]);

        const float r_out = color_math::linear_to_srgb(clamped_lin[0]);
        const float g_out = color_math::linear_to_srgb(clamped_lin[1]);
        const float b_out = color_math::linear_to_srgb(clamped_lin[2]);
        oss << r_out << ' ' << g_out << ' ' << b_out << '\n';
      }
    }
  }

  ShotMatchResult res{};
  res.cube_text = oss.str();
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
