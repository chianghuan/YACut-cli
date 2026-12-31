// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "yacut/core/color_analysis.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/cube_lut.hpp"

namespace {

using yacut::core::ColorFrameView;

struct SyntheticFrame {
  std::vector<std::uint8_t> pixels;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::int64_t timestamp_ms = 0;

  ColorFrameView view() const noexcept {
    return ColorFrameView{pixels.data(), width, height, width * 4U, timestamp_ms};
  }
};

SyntheticFrame make_gradient_frame(std::uint32_t w, std::uint32_t h, std::uint8_t min_v,
                                   std::uint8_t max_v, float r_scale, float g_scale, float b_scale,
                                   std::int64_t ts_ms = 0) {
  SyntheticFrame f{};
  f.width = w;
  f.height = h;
  f.timestamp_ms = ts_ms;
  f.pixels.resize(static_cast<std::size_t>(w) * h * 4U);
  for (std::uint32_t y = 0; y < h; ++y) {
    for (std::uint32_t x = 0; x < w; ++x) {
      const float t = (w > 1U) ? static_cast<float>(x) / static_cast<float>(w - 1U) : 0.5F;
      const float base = static_cast<float>(min_v) + t * static_cast<float>(max_v - min_v);
      const auto r = static_cast<std::uint8_t>(std::clamp(base * r_scale, 0.0F, 255.0F));
      const auto g = static_cast<std::uint8_t>(std::clamp(base * g_scale, 0.0F, 255.0F));
      const auto b = static_cast<std::uint8_t>(std::clamp(base * b_scale, 0.0F, 255.0F));
      const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4U;
      f.pixels[idx + 0U] = b;
      f.pixels[idx + 1U] = g;
      f.pixels[idx + 2U] = r;
      f.pixels[idx + 3U] = 255U;
    }
  }
  return f;
}

TEST(ColorAnalysis, AcesCctAndOklabRoundTrip) {
  // ACEScct preserves SDR [0, 1] and HDR > 1.0 accurately.
  const std::array<float, 9> test_lin = {0.0F, 0.001F, 0.0078125F, 0.05F, 0.18F,
                                         0.5F, 1.0F,   4.0F,       16.0F};
  for (float v : test_lin) {
    const float enc = yacut::core::acescct_encode(v);
    const float dec = yacut::core::acescct_decode(enc);
    const float tol = std::max(1e-4F, v * 1e-4F);
    EXPECT_NEAR(dec, v, tol);
  }
  // HDR values > 1.0 map strictly above 1.0's ACEScct value (not clipped).
  EXPECT_TRUE(yacut::core::acescct_encode(4.0F) > yacut::core::acescct_encode(1.0F));
  EXPECT_TRUE(yacut::core::acescct_encode(16.0F) > yacut::core::acescct_encode(4.0F));

  // Oklab round-trip on grays, primaries, and arbitrary colors.
  const std::array<std::array<float, 3>, 7> colors = {{
      {0.0F, 0.0F, 0.0F},
      {1.0F, 1.0F, 1.0F},
      {0.18F, 0.18F, 0.18F},
      {1.0F, 0.0F, 0.0F},
      {0.0F, 1.0F, 0.0F},
      {0.0F, 0.0F, 1.0F},
      {0.72F, 0.35F, 0.14F},
  }};
  for (const auto& rgb : colors) {
    const auto lab = yacut::core::linear_rec709_to_oklab(rgb);
    const auto back = yacut::core::oklab_to_linear_rec709(lab);
    EXPECT_NEAR(back[0], rgb[0], 1e-4F);
    EXPECT_NEAR(back[1], rgb[1], 1e-4F);
    EXPECT_NEAR(back[2], rgb[2], 1e-4F);
  }
  // Neutral gray must have near-zero chroma (a, b ~ 0).
  const auto gray_lab = yacut::core::linear_rec709_to_oklab({0.18F, 0.18F, 0.18F});
  EXPECT_NEAR(gray_lab[1], 0.0F, 1e-3F);
  EXPECT_NEAR(gray_lab[2], 0.0F, 1e-3F);
}

TEST(ColorAnalysis, ExposureAndWhiteBalanceOnSyntheticFrames) {
  // 1a. Low-peak dark frame -> lowers in_white to expand contrast.
  const SyntheticFrame dark = make_gradient_frame(64, 64, 5, 80, 1.0F, 1.0F, 1.0F, 0);
  const std::array<ColorFrameView, 1> dark_views = {dark.view()};
  auto dark_res = yacut::core::analyze_exposure_and_wb(dark_views);
  ASSERT_TRUE(dark_res.has_value());
  EXPECT_TRUE(dark_res.value().suggested_levels.in_white < 0.60F);

  // 1b. Underexposed shadows with bright highlight (backlit) -> gamma > 1.20 to lift midtones.
  SyntheticFrame backlit = make_gradient_frame(64, 64, 10, 55, 1.0F, 1.0F, 1.0F, 0);
  // Add a small 2% bright highlight patch at top-left so in_white stays near 0.9.
  for (std::uint32_t y = 0; y < 8U; ++y) {
    for (std::uint32_t x = 0; x < 10U; ++x) {
      const std::size_t idx = (static_cast<std::size_t>(y) * backlit.width + x) * 4U;
      backlit.pixels[idx + 0U] = 230U;
      backlit.pixels[idx + 1U] = 230U;
      backlit.pixels[idx + 2U] = 230U;
    }
  }
  const std::array<ColorFrameView, 1> backlit_views = {backlit.view()};
  auto backlit_res = yacut::core::analyze_exposure_and_wb(backlit_views);
  ASSERT_TRUE(backlit_res.has_value());
  EXPECT_TRUE(backlit_res.value().suggested_levels.gamma > 1.20F);

  // 2. Flat low-contrast frame (sRGB ~90..165) -> raises in_black, lowers in_white.
  const SyntheticFrame flat = make_gradient_frame(64, 64, 90, 165, 1.0F, 1.0F, 1.0F, 0);
  const std::array<ColorFrameView, 1> flat_views = {flat.view()};
  auto flat_res = yacut::core::analyze_exposure_and_wb(flat_views);
  ASSERT_TRUE(flat_res.has_value());
  EXPECT_TRUE(flat_res.value().suggested_levels.in_black > 0.25F);
  EXPECT_TRUE(flat_res.value().suggested_levels.in_white < 0.75F);

  // 3. Warm / red-tinted frame -> WB gain boosts blue relative to red.
  const SyntheticFrame warm = make_gradient_frame(64, 64, 60, 180, 1.25F, 0.95F, 0.65F, 0);
  const std::array<ColorFrameView, 1> warm_views = {warm.view()};
  auto warm_res = yacut::core::analyze_exposure_and_wb(warm_views);
  ASSERT_TRUE(warm_res.has_value());
  EXPECT_TRUE(warm_res.value().suggested_levels.wb_gain[2] >
              warm_res.value().suggested_levels.wb_gain[0] * 1.25F);
}

TEST(ColorAnalysis, TwoPassTemporalSmoothingBreaksAtSceneCut) {
  // Shot A (t = 0..4000ms): dark frames, with a 1-frame flash spike at t = 2000ms.
  // Shot B (t = 5000..9000ms): bright frames.
  std::vector<SyntheticFrame> storage;
  storage.reserve(10);
  for (std::int64_t i = 0; i < 5; ++i) {
    if (i == 2) {
      // Single-frame flash/spike within Shot A (slightly brighter, below cut or damped).
      storage.push_back(make_gradient_frame(64, 64, 30, 100, 1.0F, 1.0F, 1.0F, i * 1000));
    } else {
      storage.push_back(make_gradient_frame(64, 64, 15, 70, 1.0F, 1.0F, 1.0F, i * 1000));
    }
  }
  for (std::int64_t i = 5; i < 10; ++i) {
    storage.push_back(make_gradient_frame(64, 64, 160, 235, 1.0F, 1.0F, 1.0F, i * 1000));
  }

  std::vector<ColorFrameView> views;
  views.reserve(storage.size());
  for (const auto& f : storage) {
    views.push_back(f.view());
  }

  auto exp_res = yacut::core::analyze_exposure_and_wb(views);
  ASSERT_TRUE(exp_res.has_value());

  yacut::core::KeyframeSmoothingOptions opts{};
  opts.cut_threshold = 0.35F;
  opts.smoothing_radius = 2;
  const auto kfs = yacut::core::smooth_levels_keyframes(exp_res.value().frames, opts);

  ASSERT_EQ(kfs.in_black.size(), 10U);
  ASSERT_EQ(kfs.in_white.size(), 10U);
  ASSERT_EQ(kfs.gamma.size(), 10U);
  ASSERT_EQ(kfs.wb_gain.size(), 10U);

  // Must detect the hard scene cut at t = 5000ms.
  const bool found_cut_5000 =
      std::find(kfs.scene_cuts_ms.begin(), kfs.scene_cuts_ms.end(), 5000) !=
      kfs.scene_cuts_ms.end();
  EXPECT_TRUE(found_cut_5000);

  // Zero bleeding across the cut: frame 4 stays dark-shot in_white, frame 5 stays bright-shot.
  const float raw_shot_a_white = exp_res.value().frames[4].suggested_levels.in_white;
  const float raw_shot_b_white = exp_res.value().frames[5].suggested_levels.in_white;
  EXPECT_NEAR(kfs.in_white[4].v, raw_shot_a_white, 0.02F);
  EXPECT_NEAR(kfs.in_white[5].v, raw_shot_b_white, 0.02F);
  EXPECT_TRUE((kfs.in_white[5].v - kfs.in_white[4].v) > 0.40F);

  // Single-frame outlier at idx 2 is damped toward Shot A neighbors.
  EXPECT_NEAR(kfs.in_white[2].v, raw_shot_a_white, 0.03F);
}

TEST(ColorAnalysis, ChromaKeyAutoSamplerRecoversGreenScreen) {
  // 128x128 synthetic green-screen with slight backdrop gradient + centered skin-tone subject.
  SyntheticFrame frame{};
  frame.width = 128;
  frame.height = 128;
  frame.pixels.resize(static_cast<std::size_t>(frame.width) * frame.height * 4U);

  for (std::uint32_t y = 0; y < frame.height; ++y) {
    for (std::uint32_t x = 0; x < frame.width; ++x) {
      std::uint8_t r = 28U;
      std::uint8_t g = static_cast<std::uint8_t>(205U + (x % 11U));
      std::uint8_t b = 42U;
      // Centered foreground subject (skin-like warm beige).
      if (x >= 36U && x < 92U && y >= 28U && y < 108U) {
        r = 215U;
        g = 165U;
        b = 135U;
      }
      const std::size_t idx = (static_cast<std::size_t>(y) * frame.width + x) * 4U;
      frame.pixels[idx + 0U] = b;
      frame.pixels[idx + 1U] = g;
      frame.pixels[idx + 2U] = r;
      frame.pixels[idx + 3U] = 255U;
    }
  }

  const std::array<ColorFrameView, 1> views = {frame.view()};
  auto ck_res = yacut::core::analyze_chroma_key(views);
  ASSERT_TRUE(ck_res.has_value());

  const auto& ck = ck_res.value();
  EXPECT_EQ(ck.detected_screen, std::string("green"));
  EXPECT_NEAR(ck.suggested_chroma_key.key_color[0], 28.0F / 255.0F, 0.04F);
  EXPECT_NEAR(ck.suggested_chroma_key.key_color[1], 210.0F / 255.0F, 0.05F);
  EXPECT_NEAR(ck.suggested_chroma_key.key_color[2], 42.0F / 255.0F, 0.04F);
  EXPECT_TRUE(ck.suggested_chroma_key.similarity >= 0.10F);
  EXPECT_TRUE(ck.suggested_chroma_key.similarity <= 0.45F);
  EXPECT_TRUE(ck.suggested_chroma_key.smoothness > 0.03F);
  EXPECT_TRUE(ck.suggested_chroma_key.despill >= 0.45F);
  EXPECT_TRUE(ck.confidence > 0.70F);
}

TEST(ColorAnalysis, FitShotMatchCubeLutLoadsAndShiftsTowardReference) {
  // Cool / dim source vs warm / bright reference.
  const SyntheticFrame src = make_gradient_frame(64, 64, 40, 130, 0.75F, 0.90F, 1.15F, 0);
  const SyntheticFrame ref = make_gradient_frame(64, 64, 95, 220, 1.15F, 0.98F, 0.75F, 0);
  const std::array<ColorFrameView, 1> src_views = {src.view()};
  const std::array<ColorFrameView, 1> ref_views = {ref.view()};

  yacut::core::ShotMatchOptions opts{};
  opts.lut_size = 17U;
  opts.strength = 1.0F;
  opts.title = "UnitTest Shot Match";

  auto fit_res = yacut::core::fit_shot_match_cube_lut(src_views, ref_views, opts);
  ASSERT_TRUE(fit_res.has_value());

  const std::filesystem::path tmp_cube =
      std::filesystem::temp_directory_path() / "yacut_color_analysis_test_match.cube";
  const auto write_st = yacut::core::write_cube_lut_file(tmp_cube.string(), fit_res.value().cube_text);
  ASSERT_TRUE(write_st.ok());

  auto loaded_res = yacut::core::load_cube_lut_file(tmp_cube.string());
  std::error_code rm_ec;
  std::filesystem::remove(tmp_cube, rm_ec);

  ASSERT_TRUE(loaded_res.has_value());
  const auto& lut = loaded_res.value();
  EXPECT_TRUE(lut.valid());
  EXPECT_EQ(lut.edge_size, 17U);

  // Evaluate LUT on a representative midtone source pixel (cool/dim).
  const std::array<float, 3> sample_in = {0.25F, 0.30F, 0.38F};
  const std::array<float, 3> mapped = lut.evaluate(sample_in[0], sample_in[1], sample_in[2]);

  // Output must be warmer (R > B) and brighter than the cool/dim input.
  EXPECT_TRUE(mapped[0] > sample_in[0] + 0.10F);
  EXPECT_TRUE(mapped[0] > mapped[2]);
}

TEST(ColorAnalysis, FitShotMatchCubeLutCapturesSplitToningAndLiftedBlacks) {
  // Neutral full-range source gradient vs cinematic split-toned reference:
  // lifted cool/teal shadows (B > R, black floor lifted) + warm/golden highlights (R > B).
  const SyntheticFrame src = make_gradient_frame(64, 64, 5, 245, 1.0F, 1.0F, 1.0F, 0);

  SyntheticFrame ref{};
  ref.width = 64U;
  ref.height = 64U;
  ref.timestamp_ms = 0;
  ref.pixels.resize(static_cast<std::size_t>(64U) * 64U * 4U);
  for (std::uint32_t y = 0; y < 64U; ++y) {
    for (std::uint32_t x = 0; x < 64U; ++x) {
      const float t = static_cast<float>(x) / 63.0F;
      // Lifted shadow floor (~0.16) up to bright highlights (~0.92).
      const float base = 0.16F + t * 0.76F;
      // Cool/blue bias in shadows (t near 0), warm/orange bias in highlights (t near 1).
      const float shadow_w = std::max(0.0F, 1.0F - t * 2.2F);
      const float high_w = std::max(0.0F, (t - 0.55F) / 0.45F);
      const float r = std::clamp(base - 0.06F * shadow_w + 0.10F * high_w, 0.0F, 1.0F);
      const float g = std::clamp(base + 0.01F * shadow_w + 0.02F * high_w, 0.0F, 1.0F);
      const float b = std::clamp(base + 0.10F * shadow_w - 0.12F * high_w, 0.0F, 1.0F);
      const std::size_t idx = (static_cast<std::size_t>(y) * 64U + x) * 4U;
      ref.pixels[idx + 0U] = static_cast<std::uint8_t>(std::lround(b * 255.0F));
      ref.pixels[idx + 1U] = static_cast<std::uint8_t>(std::lround(g * 255.0F));
      ref.pixels[idx + 2U] = static_cast<std::uint8_t>(std::lround(r * 255.0F));
      ref.pixels[idx + 3U] = 255U;
    }
  }

  const std::array<ColorFrameView, 1> src_views = {src.view()};
  const std::array<ColorFrameView, 1> ref_views = {ref.view()};

  yacut::core::ShotMatchOptions opts{};
  opts.lut_size = 17U;
  opts.strength = 1.0F;
  auto fit_res = yacut::core::fit_shot_match_cube_lut(src_views, ref_views, opts);
  ASSERT_TRUE(fit_res.has_value());

  auto parsed = yacut::core::parse_cube_lut_text(fit_res.value().cube_text);
  ASSERT_TRUE(parsed.has_value());
  const auto& lut = parsed.value();
  ASSERT_TRUE(lut.valid());

  // 1) Neutral dark shadow input must lift black floor and turn cool (B > R).
  const auto shadow_out = lut.evaluate(0.12F, 0.12F, 0.12F);
  EXPECT_TRUE(shadow_out[2] > shadow_out[0] + 0.03F);
  EXPECT_TRUE(shadow_out[1] > 0.14F);

  // 2) Neutral bright highlight input must turn warm (R > B).
  const auto high_out = lut.evaluate(0.82F, 0.82F, 0.82F);
  EXPECT_TRUE(high_out[0] > high_out[2] + 0.04F);

  // 3) Luminance transfer remains strictly monotonic across shadows -> midtones -> highlights.
  const auto mid_out = lut.evaluate(0.50F, 0.50F, 0.50F);
  EXPECT_TRUE(shadow_out[1] < mid_out[1]);
  EXPECT_TRUE(mid_out[1] < high_out[1]);
}

}  // namespace
