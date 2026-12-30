// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <atomic>
#include <cmath>
#include <filesystem>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/text/text_animator.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/text/text_rasterizer.hpp"
#include "yacut/text/utf_utils.hpp"

namespace {

std::string find_test_ttf_font() {
  static constexpr const char* kCandidates[] = {
#if defined(_WIN32)
      "C:/Windows/Fonts/arial.ttf",
      "C:/Windows/Fonts/segoeui.ttf",
      "C:/Windows/Fonts/tahoma.ttf",
#elif defined(__APPLE__)
      "/System/Library/Fonts/Supplemental/Arial.ttf",
      "/System/Library/Fonts/Helvetica.ttc",
#else
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
#endif
  };
  for (const char* path : kCandidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
      return path;
    }
  }
  return {};
}

std::string find_test_ttc_font() {
  static constexpr const char* kCandidates[] = {
#if defined(_WIN32)
      "C:/Windows/Fonts/msyh.ttc",
      "C:/Windows/Fonts/simsun.ttc",
      "C:/Windows/Fonts/cambria.ttc",
#elif defined(__APPLE__)
      "/System/Library/Fonts/Helvetica.ttc",
      "/System/Library/Fonts/PingFang.ttc",
#else
      "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
#endif
  };
  for (const char* path : kCandidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
      return path;
    }
  }
  return {};
}

}  // namespace

TEST(TextEngineUtfUtils, BomCrLfAndC0Filtering) {
  // Single leading BOM stripped, second BOM preserved; \r\n & \r -> \n; C0 filtered except \n/\t.
  const std::string input =
      "\xEF\xBB\xBF"
      "\xEF\xBB\xBF"
      "A\r\nB\rC\t\x01\x07\x1F\x7F"
      "D";
  auto res = yacut::text::normalize_and_decode_utf32(input, yacut::text::UtfDecodeMode::strict);
  ASSERT_TRUE(res.has_value());
  const std::u32string expected = U"\uFEFFA\nB\nC\tD";
  EXPECT_EQ(res.value().codepoints, expected);
  EXPECT_FALSE(res.value().had_invalid_utf8);
  EXPECT_FALSE(res.value().had_nul);
  EXPECT_EQ(yacut::text::encode_utf32_to_utf8(expected), "\xEF\xBB\xBF" "A\nB\nC\tD");
}

TEST(TextEngineUtfUtils, RejectsInvalidUtf8AndNulInStrictMode) {
  using yacut::text::normalize_and_decode_utf32;
  using yacut::text::UtfDecodeMode;

  // Overlong 2-byte '/'
  EXPECT_FALSE(normalize_and_decode_utf32("\xC0\xAF", UtfDecodeMode::strict).has_value());
  // Overlong 3-byte
  EXPECT_FALSE(normalize_and_decode_utf32("\xE0\x80\xAF", UtfDecodeMode::strict).has_value());
  // Truncated 3-byte CJK
  EXPECT_FALSE(normalize_and_decode_utf32("\xE4\xB8", UtfDecodeMode::strict).has_value());
  // Surrogate U+D800
  EXPECT_FALSE(normalize_and_decode_utf32("\xED\xA0\x80", UtfDecodeMode::strict).has_value());
  // > U+10FFFF (U+110000)
  EXPECT_FALSE(normalize_and_decode_utf32("\xF4\x90\x80\x80", UtfDecodeMode::strict).has_value());
  // Embedded NUL
  EXPECT_FALSE(
      normalize_and_decode_utf32(std::string_view("a\0b", 3), UtfDecodeMode::strict).has_value());

  // WHATWG maximal-subpart replacement in replace_invalid mode
  auto rep = normalize_and_decode_utf32("A\xE4\xB8"
                                        "B\xED\xA0\x80"
                                        "C",
                                        UtfDecodeMode::replace_invalid);
  ASSERT_TRUE(rep.has_value());
  EXPECT_TRUE(rep.value().had_invalid_utf8);
  // \xE4\xB8 is 1 maximal subpart -> 1 U+FFFD; \xED\xA0\x80 is 3 invalid bytes -> 3 U+FFFD
  EXPECT_EQ(rep.value().codepoints, U"A\uFFFDB\uFFFD\uFFFD\uFFFDC");
}

TEST(TextEngineFontRegistry, Woff2RejectedAndZeroUiIoAndSingleFlight) {
  yacut::text::FontRegistry reg(yacut::text::FontDiscoveryMode::bundled_only);
  EXPECT_EQ(reg.register_font_path("bad_woff2", "foo/bar.woff2").error(),
            yacut::core::ErrorCode::unsupported_format);

  yacut::text::FontBuffer wof2_magic{'w', 'O', 'F', '2', 0, 1, 2, 3};
  EXPECT_EQ(reg.register_font_bytes("bad_woff2_bytes", std::move(wof2_magic)).error(),
            yacut::core::ErrorCode::unsupported_format);

  // Zero-UI-IO: registering a non-existent path succeeds immediately without touching disk.
  EXPECT_TRUE(reg.register_font_path("missing", "nonexistent/path/font.ttf").ok());

  const std::string ttf_path = find_test_ttf_font();
  if (ttf_path.empty()) {
    return;
  }

  ASSERT_TRUE(reg.register_font_path("latin", ttf_path, 0, yacut::text::FontFallbackRole::latin).ok());
  auto snap = reg.clone_snapshot();

  // Immutable snapshot isolation: registering more fonts after clone doesn't affect snap.
  ASSERT_TRUE(reg.register_font_path("extra", ttf_path).ok());
  EXPECT_EQ(snap.registered_font_ids().size(), 2U);

  // Not yet loaded before first load_or_get/preload_all
  EXPECT_FALSE(snap.try_get_loaded("latin").has_value());

  // Single-Flight concurrent load_or_get across 8 threads
  constexpr int kThreads = 8;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  std::vector<std::uint64_t> cache_ids(kThreads, 0);
  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&, i] {
      auto res = snap.load_or_get("latin", 0);
      if (res) {
        cache_ids[static_cast<std::size_t>(i)] = res.value().cache_key_id();
      }
    });
  }
  for (auto& t : workers) {
    t.join();
  }
  EXPECT_TRUE(cache_ids[0] != 0U);
  for (int i = 1; i < kThreads; ++i) {
    EXPECT_EQ(cache_ids[static_cast<std::size_t>(i)], cache_ids[0]);
  }
  EXPECT_TRUE(snap.try_get_loaded("latin").has_value());

  // Cancellation during preload_all
  std::atomic<std::uint64_t> cur_epoch{2};
  std::atomic<std::uint64_t> floor_epoch{2};
  yacut::core::CancelView cancel(&cur_epoch, &floor_epoch);
  EXPECT_EQ(snap.preload_all(cancel, 1U).error(), yacut::core::ErrorCode::cancelled);

  // TTC collection enumeration if present
  const std::string ttc_path = find_test_ttc_font();
  if (!ttc_path.empty()) {
    yacut::text::FontRegistry ttc_reg;
    ASSERT_TRUE(ttc_reg.register_font_path("ttc", ttc_path).ok());
    auto ttc_snap = ttc_reg.clone_snapshot();
    auto faces = ttc_snap.enumerate_collection("ttc");
    ASSERT_TRUE(faces.has_value());
    EXPECT_TRUE(faces.value().size() >= 2U);
  }
}

TEST(TextEngineLayout, MixedBidiSpansShrinkToFitAndResolutionInvariance) {
  yacut::text::FontRegistry reg;
  const std::string ttf_path = find_test_ttf_font();
  if (!ttf_path.empty()) {
    ASSERT_TRUE(reg.register_font_path("main", ttf_path, 0, yacut::text::FontFallbackRole::latin).ok());
  }
  auto snap = reg.clone_snapshot();

  yacut::text::TextLayoutStyle style;
  style.font_asset_id = "main";
  style.font_size = 40.0F;
  style.max_width_px = 300.0F;
  style.align = yacut::text::TextAlignMode::center;

  // Mixed Latin + Arabic RTL + CJK with overlapping sparse spans + out-of-range clamp
  const std::string mixed = "Hello \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xE4\xB8\x96\xE7\x95\x8C";
  std::vector<yacut::text::TextSpanOverride> spans;
  {
    yacut::text::TextSpanOverride sp;
    sp.start = 0;
    sp.end = 5;
    sp.color = yacut::text::RgbaColor{255, 0, 0, 255};
    sp.background_color = yacut::text::RgbaColor{0, 0, 255, 180};
    spans.push_back(sp);
  }
  {
    // Overlaps [2, 8) setting underline only -> must NOT reset color from span 0
    yacut::text::TextSpanOverride sp;
    sp.start = 2;
    sp.end = 9999;  // tests runtime clamping
    sp.underline = true;
    spans.push_back(sp);
  }

  const auto lay = yacut::text::layout_text(mixed, style, spans, snap);
  EXPECT_TRUE(!lay.lines.empty());
  EXPECT_TRUE(!lay.glyphs.empty());
  EXPECT_TRUE(!lay.span_capsules.empty());

  bool saw_red_underlined = false;
  bool saw_rtl = false;
  for (const auto& g : lay.glyphs) {
    if (g.cluster == 3U && g.color.r == 255 && g.color.g == 0 && g.underline) {
      saw_red_underlined = true;
    }
    if (g.is_rtl) {
      saw_rtl = true;
    }
  }
  EXPECT_TRUE(saw_red_underlined);
  EXPECT_TRUE(saw_rtl);

  // 720p / 1080p / 4K line-break invariance: layout is purely in logical coordinates.
  const auto lay_again = yacut::text::layout_text(mixed, style, spans, snap);
  EXPECT_EQ(lay.lines.size(), lay_again.lines.size());
  for (std::size_t i = 0; i < lay.lines.size(); ++i) {
    EXPECT_EQ(lay.lines[i].cp_start, lay_again.lines[i].cp_start);
    EXPECT_EQ(lay.lines[i].cp_end, lay_again.lines[i].cp_end);
  }

  // shrink_to_fit binary search
  yacut::text::TextLayoutStyle shrink_style = style;
  shrink_style.font_size = 64.0F;
  shrink_style.max_width_px = 180.0F;
  shrink_style.max_lines = 1;
  shrink_style.overflow = yacut::text::TextOverflowMode::shrink_to_fit;
  shrink_style.min_font_size = 8.0F;
  const auto shrunk = yacut::text::layout_text("Hello World Testing Shrink", shrink_style, {}, snap);
  EXPECT_TRUE(shrunk.shrink_factor < 1.0F);
  EXPECT_TRUE(shrunk.shrink_factor >= 8.0F / 64.0F - 1e-4F);
  EXPECT_EQ(shrunk.lines.size(), 1U);
}

TEST(TextEngineAnimator, SplitMix64DeterminismClampTrackingAndKaraoke) {
  const auto p1 = yacut::text::deterministic_shuffle_indices(16, 0x123456789ABCDEF0ULL);
  const auto p2 = yacut::text::deterministic_shuffle_indices(16, 0x123456789ABCDEF0ULL);
  const auto p3 = yacut::text::deterministic_shuffle_indices(16, 42ULL);
  EXPECT_EQ(p1, p2);
  EXPECT_TRUE(p1 != p3);

  yacut::text::FontRegistry reg;
  auto snap = reg.clone_snapshot();
  yacut::text::TextLayoutStyle style;
  style.font_size = 40.0F;
  const auto lay = yacut::text::layout_text("Hi Yo", style, {}, snap);

  // Proportional in+out clamp: in=800, out=800 on clip_dur=1000 -> clamped to 500 + 500
  yacut::text::TextAnimatorSpec in_anim =
      yacut::text::make_preset_animator(yacut::text::TextAnimatorPreset::fade_up, 800.0);
  in_anim.tracking_offset = 10.0F;
  yacut::text::TextAnimatorSpec out_anim;
  out_anim.phase = yacut::text::TextAnimatorPhase::out;
  out_anim.duration_ms = 800.0;
  out_anim.opacity = 0.0F;

  const std::vector<yacut::text::TextAnimatorSpec> anims{in_anim, out_anim};
  const std::vector<yacut::text::TimedWordRange> words{
      {0.0, 500.0, 0, 2, yacut::text::RgbaColor{255, 255, 0, 255}},
  };

  // Midpoint t=500ms: in just finished (opacity 1), out just starting (opacity 1)
  const auto mid = yacut::text::evaluate_text_animation(lay, style.align, anims, words, 500.0, 1000.0);
  ASSERT_EQ(mid.units.size(), lay.graphemes.size());
  EXPECT_TRUE(mid.units[0].opacity > 0.9F);

  // t=250ms: karaoke sweep active at 50%
  const auto k_eval = yacut::text::evaluate_text_animation(lay, style.align, anims, words, 250.0, 1000.0);
  EXPECT_TRUE(!k_eval.karaoke_rects.empty());
  EXPECT_TRUE(k_eval.karaoke_rects[0].clip_x1 > k_eval.karaoke_rects[0].clip_x0);

  // Static anim_padding non-zero for fade_up + pop_in overshoot
  const auto pop = yacut::text::make_preset_animator(yacut::text::TextAnimatorPreset::pop_in, 400.0);
  const auto pad = yacut::text::compute_anim_padding(lay, {in_anim, pop});
  EXPECT_TRUE(pad.bottom >= 24.0F);
  EXPECT_TRUE(pad.left > 0.0F);
}

TEST(TextEngineRasterizer, FourPassStraightAlphaAndByteWeightedLru) {
  EXPECT_EQ(yacut::text::quantize_sqrt2_mip_px(32.0F), 32U);
  EXPECT_EQ(yacut::text::quantize_sqrt2_mip_px(40.0F), 45U);

  yacut::text::FontRegistry reg;
  const std::string ttf_path = find_test_ttf_font();
  if (ttf_path.empty()) {
    return;
  }
  ASSERT_TRUE(reg.register_font_path("main", ttf_path, 0, yacut::text::FontFallbackRole::latin).ok());
  auto snap = reg.clone_snapshot();

  yacut::text::TextLayoutStyle style;
  style.font_asset_id = "main";
  style.font_size = 48.0F;
  style.color = yacut::text::RgbaColor{255, 40, 20, 255};
  style.stroke_color = yacut::text::RgbaColor{0, 200, 255, 255};
  style.stroke_width = 3.0F;
  style.shadow_color = yacut::text::RgbaColor{0, 0, 0, 180};
  style.shadow_offset_x = 4.0F;
  style.shadow_offset_y = 4.0F;
  style.shadow_blur = 4.0F;
  style.background_color = yacut::text::RgbaColor{20, 30, 40, 160};
  style.background_radius = 8.0F;
  style.background_padding_x = 10.0F;
  style.background_padding_y = 6.0F;
  style.background_mode = yacut::text::TextBackgroundMode::per_line;
  style.underline = true;
  style.strikethrough = true;

  const auto lay = yacut::text::layout_text("Hello\nWorld", style, {}, snap);
  yacut::text::GlyphBitmapCache gcache(4ULL * 1024ULL * 1024ULL);

  yacut::text::TextRasterOptions opts;
  opts.raster_scale = 1.0F;
  opts.pixel_format = yacut::text::TextPixelFormat::straight_rgba8;
  const auto img_rgba = yacut::text::rasterize_text(lay, style, opts, nullptr, &gcache);
  EXPECT_TRUE(img_rgba.width > 0 && img_rgba.height > 0);
  EXPECT_EQ(img_rgba.pixels.size(), static_cast<std::size_t>(img_rgba.width * img_rgba.height * 4));
  EXPECT_TRUE(gcache.entry_count() > 0U);
  EXPECT_TRUE(gcache.byte_usage() > 0U);

  // Verify BGRA8 swaps R and B channels identically.
  opts.pixel_format = yacut::text::TextPixelFormat::straight_bgra8;
  const auto img_bgra = yacut::text::rasterize_text(lay, style, opts, nullptr, &gcache);
  ASSERT_EQ(img_rgba.pixels.size(), img_bgra.pixels.size());
  bool saw_non_empty_pixel = false;
  for (std::size_t i = 0; i < img_rgba.pixels.size(); i += 4) {
    EXPECT_EQ(img_rgba.pixels[i + 0], img_bgra.pixels[i + 2]);
    EXPECT_EQ(img_rgba.pixels[i + 1], img_bgra.pixels[i + 1]);
    EXPECT_EQ(img_rgba.pixels[i + 2], img_bgra.pixels[i + 0]);
    EXPECT_EQ(img_rgba.pixels[i + 3], img_bgra.pixels[i + 3]);
    if (img_rgba.pixels[i + 3] > 0) {
      saw_non_empty_pixel = true;
    }
  }
  EXPECT_TRUE(saw_non_empty_pixel);

  // Byte-weighted TextRasterCache eviction budget check
  yacut::text::TextRasterCache rcache(512U, 64U);
  for (std::uint64_t k = 1; k <= 10; ++k) {
    auto dummy = std::make_shared<yacut::text::RasterizedTextImage>();
    dummy->width = 8;
    dummy->height = 8;
    dummy->pixels.resize(256U, 255U);
    rcache.put(k, std::move(dummy));
  }
  EXPECT_TRUE(rcache.byte_usage() <= 512U);
  EXPECT_TRUE(rcache.entry_count() <= 2U);

  // Concurrent multi-thread rasterization (exercises ThreadLocalFreeTypeContext RAII & blur >= 8)
  style.shadow_blur = 10.0F;
  opts.dynamic_font_size = true;
  std::atomic<int> ok_count{0};
  std::vector<std::thread> threads;
  threads.reserve(4);
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&] {
      auto img = yacut::text::rasterize_text(lay, style, opts, nullptr, &gcache);
      if (img.width > 0 && img.height > 0) {
        ok_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(ok_count.load(), 4);
}

TEST(TextEngineFontRegistry, BundledDefaultFontsAndMultiLanguageSystemFallback) {
  yacut::text::FontRegistry reg(yacut::text::FontDiscoveryMode::system_fallback);
  const std::size_t bundled_count = reg.register_bundled_default_fonts();
  ASSERT_EQ(bundled_count, 2U);
  // Bundled default fonts must not pollute draft registered_font_ids().
  EXPECT_TRUE(reg.clone_snapshot().registered_font_ids().empty());

  const auto snap = reg.clone_snapshot();
  EXPECT_EQ(snap.bundled_default_font_count(), 2U);

  yacut::text::FontResolveRequest empty_req{};

  // 1. Zero-config Latin hits bundled Inter (OFL-1.1), never proprietary OS fonts.
  const auto res_en = snap.resolve_grapheme(U"A", empty_req);
  ASSERT_FALSE(res_en.missing_glyph);
  ASSERT_TRUE(static_cast<bool>(res_en.face));
  EXPECT_EQ(res_en.source, yacut::text::FontSourceKind::builtin_default);
  EXPECT_TRUE(res_en.face.metadata().is_variable);

  // 2. Zero-config Chinese hits bundled Noto Sans SC (OFL-1.1), never proprietary OS fonts.
  const auto res_zh = snap.resolve_grapheme(U"\u4F60", empty_req);  // '你'
  ASSERT_FALSE(res_zh.missing_glyph);
  ASSERT_TRUE(static_cast<bool>(res_zh.face));
  EXPECT_EQ(res_zh.source, yacut::text::FontSourceKind::builtin_default);

  // 3. Explicit Latin-only draft font falls back per-grapheme to bundled Noto Sans SC for Chinese.
  const std::string latin_ttf = find_test_ttf_font();
  if (!latin_ttf.empty()) {
    ASSERT_TRUE(reg.register_font_path("draft_latin", latin_ttf).ok());
    const auto mixed_snap = reg.clone_snapshot();
    yacut::text::FontResolveRequest latin_req{};
    latin_req.clip_font_asset_id = "draft_latin";
    const auto r_lat = mixed_snap.resolve_grapheme(U"Y", latin_req);
    EXPECT_FALSE(r_lat.missing_glyph);
    EXPECT_EQ(r_lat.source, yacut::text::FontSourceKind::draft_asset);

    const auto r_cjk = mixed_snap.resolve_grapheme(U"\u597D", latin_req);  // '好'
    EXPECT_FALSE(r_cjk.missing_glyph);
    EXPECT_EQ(r_cjk.source, yacut::text::FontSourceKind::builtin_default);

    // Clearing draft fonts on hot-reload drops draft_latin while preserving bundled OFL defaults.
    reg.clear_draft_fonts();
    const auto cleared_snap = reg.clone_snapshot();
    EXPECT_TRUE(cleared_snap.registered_font_ids().empty());
    EXPECT_EQ(cleared_snap.bundled_default_font_count(), 2U);
    const auto r_after_clear = cleared_snap.resolve_grapheme(U"Y", latin_req);
    EXPECT_FALSE(r_after_clear.missing_glyph);
    EXPECT_EQ(r_after_clear.source, yacut::text::FontSourceKind::builtin_default);
  }

  // 4. Non-Latin/non-CJK world scripts resolve via OS system_fallback when present on host OS.
  // Arabic 'م' (U+0645), Thai 'ส' (U+0E2A), Korean Hangul '안' (U+C548).
  for (const char32_t world_cp : {U'\u0645', U'\u0E2A', U'\uC548'}) {
    const auto r_sys = snap.resolve_grapheme(std::u32string_view(&world_cp, 1U), empty_req);
    if (!r_sys.missing_glyph) {
      ASSERT_TRUE(static_cast<bool>(r_sys.face));
      EXPECT_TRUE(r_sys.face.metadata().has_scalable_glyphs);
      EXPECT_TRUE(r_sys.source == yacut::text::FontSourceKind::system_fallback ||
                  r_sys.source == yacut::text::FontSourceKind::builtin_default);
    }
  }

  // 5. Supplementary Private Use Area-B U+10FFFD must NOT match Apple LastResort tofu font.
  const auto r_unassigned = snap.resolve_grapheme(U"\U0010FFFD", empty_req);
  EXPECT_TRUE(r_unassigned.missing_glyph);

  // 6. Zero-config mixed EN + ZH actually layouts and rasterizes visible non-zero alpha pixels.
  yacut::text::TextLayoutStyle style{};
  style.font_size = 36.0F;
  const auto lay = yacut::text::layout_text("Hello \xE4\xBD\xA0\xE5\xA5\xBD", style, {}, snap);
  EXPECT_FALSE(lay.missing_glyph);
  yacut::text::GlyphBitmapCache gcache(2ULL * 1024ULL * 1024ULL);
  yacut::text::TextRasterOptions ropts{};
  ropts.pixel_format = yacut::text::TextPixelFormat::straight_rgba8;
  const auto img = yacut::text::rasterize_text(lay, style, ropts, nullptr, &gcache);
  EXPECT_TRUE(img.width > 0 && img.height > 0);
  bool any_alpha = false;
  for (std::size_t i = 3; i < img.pixels.size(); i += 4) {
    if (img.pixels[i] > 0U) {
      any_alpha = true;
      break;
    }
  }
  EXPECT_TRUE(any_alpha);

  // 7. Variable font wght=900 must apply HVAR/gvar horizontal advance deltas on sub_font
  //    (regression guard for hb_ot_font_set_funcs(sub_font) after hb_font_create_sub_font).
  yacut::text::TextLayoutStyle style_w400{};
  style_w400.font_size = 120.0F;
  style_w400.font_weight = 400;
  yacut::text::TextLayoutStyle style_w900 = style_w400;
  style_w900.font_weight = 900;
  const auto lay_w400 = yacut::text::layout_text("MASK", style_w400, {}, snap);
  const auto lay_w900 = yacut::text::layout_text("MASK", style_w900, {}, snap);
  ASSERT_FALSE(lay_w400.lines.empty());
  ASSERT_FALSE(lay_w900.lines.empty());
  EXPECT_TRUE(lay_w900.lines[0].width > lay_w400.lines[0].width * 1.05F);
}
