// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#define EXPECT_GT(lhs, rhs)                                                           \
  do {                                                                                \
    const auto ng_lhs = (lhs);                                                        \
    const auto ng_rhs = (rhs);                                                        \
    if (!(ng_lhs > ng_rhs)) {                                                         \
      ::yacut::test::report_failure(                                                  \
          __FILE__, __LINE__,                                                         \
          std::string("expected " #lhs " > " #rhs ", got ") +                         \
              ::yacut::test::describe(ng_lhs) + " vs " +                              \
              ::yacut::test::describe(ng_rhs),                                        \
          false);                                                                     \
    }                                                                                 \
  } while (0)

#define EXPECT_GE(lhs, rhs)                                                           \
  do {                                                                                \
    const auto ng_lhs = (lhs);                                                        \
    const auto ng_rhs = (rhs);                                                        \
    if (!(ng_lhs >= ng_rhs)) {                                                        \
      ::yacut::test::report_failure(                                                  \
          __FILE__, __LINE__,                                                         \
          std::string("expected " #lhs " >= " #rhs ", got ") +                        \
              ::yacut::test::describe(ng_lhs) + " vs " +                              \
              ::yacut::test::describe(ng_rhs),                                        \
          false);                                                                     \
    }                                                                                 \
  } while (0)

#define EXPECT_LT(lhs, rhs)                                                           \
  do {                                                                                \
    const auto ng_lhs = (lhs);                                                        \
    const auto ng_rhs = (rhs);                                                        \
    if (!(ng_lhs < ng_rhs)) {                                                         \
      ::yacut::test::report_failure(                                                  \
          __FILE__, __LINE__,                                                         \
          std::string("expected " #lhs " < " #rhs ", got ") +                         \
              ::yacut::test::describe(ng_lhs) + " vs " +                              \
              ::yacut::test::describe(ng_rhs),                                        \
          false);                                                                     \
    }                                                                                 \
  } while (0)

#define EXPECT_LE(lhs, rhs)                                                           \
  do {                                                                                \
    const auto ng_lhs = (lhs);                                                        \
    const auto ng_rhs = (rhs);                                                        \
    if (!(ng_lhs <= ng_rhs)) {                                                        \
      ::yacut::test::report_failure(                                                  \
          __FILE__, __LINE__,                                                         \
          std::string("expected " #lhs " <= " #rhs ", got ") +                        \
              ::yacut::test::describe(ng_lhs) + " vs " +                              \
              ::yacut::test::describe(ng_rhs),                                        \
          false);                                                                     \
    }                                                                                 \
  } while (0)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/config.hpp"
#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/color_math.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/effect/effect_evaluator.hpp"
#include "yacut/effect/effect_manifest.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/effect/lua_effect_evaluator.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/vector/colr_glyph.hpp"
#include "yacut/vector/svg_document.hpp"
#include "yacut/vector/svg_style_inliner.hpp"
#include "yacut/vector/vector_path.hpp"
#include "yacut/vector/vector_scene.hpp"
#include "yacut/vector/vector_shader.hpp"
#include "yacut/vector/vector_text.hpp"

#if defined(__APPLE__) && YACUT_HAS_METAL && YACUT_HAS_FFMPEG
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

#if defined(YACUT_TEST_HAS_VULKAN)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace {

using yacut::core::AnimValueType;
using yacut::core::ErrorCode;
using yacut::core::EvaluatedValue;
using yacut::core::PixelFormat;
using yacut::effect::EffectKind;
using yacut::effect::EffectPackage;
using yacut::effect::EffectParamDecl;
using yacut::effect::EffectViewBox;
using yacut::effect::EvaluatedArgs;
using yacut::effect::InlineEffectSpec;
using yacut::effect::InlineShaderSpec;
using yacut::effect::LuaEffectParamEvaluator;
using yacut::effect::LuaSandboxConfig;
using yacut::effect::NamedEvaluatedArg;
using yacut::effect::PassKind;
using yacut::effect::PortExport;
using yacut::effect::SystemUniforms;
using yacut::vector::SvgNodeOverride;
using yacut::vector::SvgStyleOverrides;
using yacut::vector::VectorColor4f;
using yacut::vector::VectorGradientStop;
using yacut::vector::VectorLinearGradient;
using yacut::vector::VectorNoiseKind;
using yacut::vector::VectorNoiseOptions;
using yacut::vector::VectorPaint;
using yacut::vector::VectorPath;
using yacut::vector::VectorRadialGradient;
using yacut::vector::VectorRect;
using yacut::vector::VectorScene;
using yacut::vector::VectorSceneBuilder;
using yacut::vector::VectorShader;
using yacut::vector::VectorSkslChildBinding;
using yacut::vector::VectorSkslUniformValue;
using yacut::vector::VectorStrokeCap;
using yacut::vector::VectorSweepGradient;
using yacut::vector::VectorTrimSpec;

float f16_to_f32(std::uint16_t h) noexcept {
  const std::uint32_t hu = static_cast<std::uint32_t>(h);
  const std::uint32_t sign = (hu & 0x8000U) << 16U;
  const std::uint32_t exp = (hu >> 10U) & 0x1FU;
  const std::uint32_t mant = hu & 0x03FFU;
  std::uint32_t bits = 0U;
  if (exp == 0U) {
    if (mant == 0U) {
      bits = sign;
    } else {
      std::uint32_t m = mant;
      std::int32_t e = -14;
      while ((m & 0x0400U) == 0U) {
        m <<= 1U;
        --e;
      }
      m &= 0x03FFU;
      bits = sign | (static_cast<std::uint32_t>(e + 127) << 23U) | (m << 13U);
    }
  } else if (exp == 31U) {
    bits = sign | 0x7F800000U | (mant << 13U);
  } else {
    bits = sign | ((exp + 112U) << 23U) | (mant << 13U);
  }
  float out = 0.0F;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

template <typename T>
T read_ubo_field(const std::vector<std::byte>& buf, std::size_t offset) {
  T val{};
  std::memcpy(&val, buf.data() + offset, sizeof(T));
  return val;
}

struct RgbaFloatPixel {
  float r = 0.0F;
  float g = 0.0F;
  float b = 0.0F;
  float a = 0.0F;
};

RgbaFloatPixel sample_rgba16f(const std::vector<std::uint16_t>& buf, std::uint32_t width,
                              std::uint32_t x, std::uint32_t y) noexcept {
  const std::size_t base = (static_cast<std::size_t>(y) * width + x) * 4U;
  return RgbaFloatPixel{
      f16_to_f32(buf[base + 0U]),
      f16_to_f32(buf[base + 1U]),
      f16_to_f32(buf[base + 2U]),
      f16_to_f32(buf[base + 3U]),
  };
}

std::size_t count_non_transparent_rgba8(const std::vector<std::uint8_t>& rgba,
                                        std::uint8_t min_alpha = 8U) noexcept {
  std::size_t count = 0U;
  for (std::size_t i = 3U; i < rgba.size(); i += 4U) {
    if (rgba[i] >= min_alpha) {
      ++count;
    }
  }
  return count;
}

struct PixelBoundingBox {
  bool valid = false;
  std::uint32_t min_x = 0U;
  std::uint32_t min_y = 0U;
  std::uint32_t max_x = 0U;
  std::uint32_t max_y = 0U;

  std::uint32_t width() const noexcept { return valid ? (max_x - min_x + 1U) : 0U; }
  std::uint32_t height() const noexcept { return valid ? (max_y - min_y + 1U) : 0U; }
};

PixelBoundingBox compute_alpha_bbox_rgba8(const std::vector<std::uint8_t>& rgba,
                                          std::uint32_t w, std::uint32_t h,
                                          std::uint8_t alpha_thresh = 16U) noexcept {
  PixelBoundingBox box;
  for (std::uint32_t y = 0U; y < h; ++y) {
    for (std::uint32_t x = 0U; x < w; ++x) {
      const std::uint8_t a = rgba[(static_cast<std::size_t>(y) * w + x) * 4U + 3U];
      if (a >= alpha_thresh) {
        if (!box.valid) {
          box.valid = true;
          box.min_x = box.max_x = x;
          box.min_y = box.max_y = y;
        } else {
          box.min_x = std::min(box.min_x, x);
          box.min_y = std::min(box.min_y, y);
          box.max_x = std::max(box.max_x, x);
          box.max_y = std::max(box.max_y, y);
        }
      }
    }
  }
  return box;
}

EffectPackage compile_pure_lua_generator(std::string lua_source,
                                         std::vector<EffectParamDecl> params = {},
                                         std::optional<EffectViewBox> view_box = std::nullopt,
                                         std::unordered_map<std::string, std::string> svgs = {}) {
  InlineEffectSpec spec;
  spec.id = "com.yacut.test.lua_vector_gen";
  spec.version = "1.0.0";
  spec.kind = EffectKind::generator;
  spec.view_box = view_box;
  spec.script_source = std::move(lua_source);
  spec.params = std::move(params);
  spec.svgs = std::move(svgs);
  std::vector<yacut::effect::ShaderCompileDiagnostic> diags;
  auto pkg = yacut::effect::compile_inline_effect_package(spec, &diags);
  if (!pkg.has_value()) {
    for (const auto& d : diags) {
      std::fprintf(stderr, "[compile_pure_lua_generator diag] %s:%d: %s\n", d.shader_name.c_str(),
                   d.line, d.message.c_str());
    }
    std::abort();
  }
  return std::move(pkg.value());
}

// Synthetic COLRv0 memory TrueType font builder (maps 'A' -> multicolored red+green layered glyph)
struct SfntWriter {
  std::vector<std::uint8_t> data;
  void u8(std::uint8_t v) { data.push_back(v); }
  void u16(std::uint16_t v) {
    const unsigned uv = static_cast<unsigned>(v);
    data.push_back(static_cast<std::uint8_t>((uv >> 8U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>(uv & 0xFFU));
  }
  void i16(std::int16_t v) { u16(static_cast<std::uint16_t>(v)); }
  void u32(std::uint32_t v) {
    data.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  }
  void tag(const char t[4]) {
    for (int i = 0; i < 4; ++i) data.push_back(static_cast<std::uint8_t>(t[i]));
  }
  void zeros(std::size_t n) { data.insert(data.end(), n, 0U); }
  void pad4() {
    while ((data.size() & 3U) != 0U) data.push_back(0U);
  }
};

std::vector<std::uint8_t> make_rect_glyf(std::int16_t x0, std::int16_t y0, std::int16_t x1,
                                         std::int16_t y1) {
  SfntWriter w;
  w.i16(1);
  w.i16(x0);
  w.i16(y0);
  w.i16(x1);
  w.i16(y1);
  w.u16(3);
  w.u16(0);
  for (int i = 0; i < 4; ++i) w.u8(0x01);
  w.i16(x0);
  w.i16(0);
  w.i16(static_cast<std::int16_t>(x1 - x0));
  w.i16(0);
  w.i16(y0);
  w.i16(static_cast<std::int16_t>(y1 - y0));
  w.i16(0);
  w.i16(static_cast<std::int16_t>(y0 - y1));
  w.pad4();
  return w.data;
}

std::vector<std::uint8_t> build_colr_v0_test_ttf() {
  std::map<std::string, std::vector<std::uint8_t>> tables;
  {
    const auto g0 = make_rect_glyf(50, 50, 750, 750);
    const auto g1 = make_rect_glyf(0, 0, 800, 800);
    const auto g2 = make_rect_glyf(200, 200, 600, 600);
    SfntWriter glyf;
    SfntWriter loca;
    loca.u32(0U);
    glyf.data.insert(glyf.data.end(), g0.begin(), g0.end());
    loca.u32(static_cast<std::uint32_t>(glyf.data.size()));
    glyf.data.insert(glyf.data.end(), g1.begin(), g1.end());
    loca.u32(static_cast<std::uint32_t>(glyf.data.size()));
    glyf.data.insert(glyf.data.end(), g2.begin(), g2.end());
    loca.u32(static_cast<std::uint32_t>(glyf.data.size()));
    tables["glyf"] = std::move(glyf.data);
    tables["loca"] = std::move(loca.data);
  }
  {
    SfntWriter head;
    head.u32(0x00010000U);
    head.u32(0x00010000U);
    head.u32(0U);
    head.u32(0x5F0F3CF5U);
    head.u16(0x000BU);
    head.u16(1000U);
    head.zeros(16U);
    head.i16(0);
    head.i16(0);
    head.i16(800);
    head.i16(800);
    head.u16(0U);
    head.u16(8U);
    head.i16(2);
    head.i16(1);
    head.i16(0);
    tables["head"] = std::move(head.data);
  }
  {
    SfntWriter hhea;
    hhea.u32(0x00010000U);
    hhea.i16(800);
    hhea.i16(-200);
    hhea.i16(0);
    hhea.u16(1000U);
    hhea.i16(0);
    hhea.i16(0);
    hhea.i16(800);
    hhea.i16(1);
    hhea.i16(0);
    hhea.i16(0);
    hhea.zeros(8U);
    hhea.i16(0);
    hhea.u16(3U);
    tables["hhea"] = std::move(hhea.data);
  }
  {
    SfntWriter hmtx;
    for (int i = 0; i < 3; ++i) {
      hmtx.u16(900U);
      hmtx.i16(0);
    }
    tables["hmtx"] = std::move(hmtx.data);
  }
  {
    SfntWriter maxp;
    maxp.u32(0x00010000U);
    maxp.u16(3U);
    maxp.u16(8U);
    maxp.u16(2U);
    maxp.zeros(22U);
    tables["maxp"] = std::move(maxp.data);
  }
  {
    SfntWriter os2;
    os2.u16(1U);
    os2.i16(500);
    os2.u16(400U);
    os2.u16(5U);
    os2.zeros(70U);
    tables["OS/2"] = std::move(os2.data);
  }
  {
    SfntWriter name;
    name.u16(0U);
    name.u16(0U);
    name.u16(6U);
    tables["name"] = std::move(name.data);
  }
  {
    SfntWriter post;
    post.u32(0x00030000U);
    post.zeros(28U);
    tables["post"] = std::move(post.data);
  }
  {
    // cmap format 4 mapping 'A' (65) -> gid 1
    SfntWriter cmap;
    cmap.u16(0U);
    cmap.u16(1U);
    cmap.u16(3U);
    cmap.u16(1U);
    cmap.u32(12U);
    cmap.u16(4U);
    cmap.u16(32U);
    cmap.u16(0U);
    cmap.u16(4U);
    cmap.u16(2U);
    cmap.u16(1U);
    cmap.u16(0U);
    cmap.u16(65U);
    cmap.u16(0xFFFFU);
    cmap.u16(0U);
    cmap.u16(65U);
    cmap.u16(0xFFFFU);
    cmap.i16(-64);
    cmap.i16(1);
    cmap.u16(0U);
    cmap.u16(0U);
    tables["cmap"] = std::move(cmap.data);
  }
  {
    // CPAL v0: palette[0] = Red (BGRA 0, 0, 255, 255), palette[1] = Green (BGRA 0, 255, 0, 255)
    SfntWriter cpal;
    cpal.u16(0U);
    cpal.u16(2U);
    cpal.u16(1U);
    cpal.u16(2U);
    cpal.u32(14U);
    cpal.u16(0U);
    cpal.u8(0U);
    cpal.u8(0U);
    cpal.u8(255U);
    cpal.u8(255U);
    cpal.u8(0U);
    cpal.u8(255U);
    cpal.u8(0U);
    cpal.u8(255U);
    tables["CPAL"] = std::move(cpal.data);
  }
  {
    // COLR v0: gid 1 -> layer 0 (gid 1, palette 0 Red) + layer 1 (gid 2, palette 1 Green)
    SfntWriter colr;
    colr.u16(0U);
    colr.u16(1U);
    colr.u32(14U);
    colr.u32(20U);
    colr.u16(2U);
    // BaseGlyphRecord[0]
    colr.u16(1U);
    colr.u16(0U);
    colr.u16(2U);
    // LayerRecord[0..1]
    colr.u16(1U);
    colr.u16(0U);
    colr.u16(2U);
    colr.u16(1U);
    tables["COLR"] = std::move(colr.data);
  }

  const auto num_tables = static_cast<std::uint16_t>(tables.size());
  std::uint16_t search_range = 16U;
  std::uint16_t entry_selector = 0U;
  while (search_range * 2U <= num_tables * 16U) {
    search_range = static_cast<std::uint16_t>(search_range * 2U);
    ++entry_selector;
  }
  const auto range_shift = static_cast<std::uint16_t>(num_tables * 16U - search_range);

  SfntWriter out;
  out.u32(0x00010000U);
  out.u16(num_tables);
  out.u16(search_range);
  out.u16(entry_selector);
  out.u16(range_shift);

  std::uint32_t offset = 12U + static_cast<std::uint32_t>(num_tables) * 16U;
  for (const auto& [tname, tbytes] : tables) {
    std::uint32_t csum = 0U;
    for (std::size_t i = 0U; i < tbytes.size(); i += 4U) {
      std::uint32_t w = 0U;
      for (std::size_t b = 0U; b < 4U; ++b) {
        w = (w << 8U) | ((i + b < tbytes.size()) ? tbytes[i + b] : 0U);
      }
      csum += w;
    }
    out.tag(tname.c_str());
    out.u32(csum);
    out.u32(offset);
    out.u32(static_cast<std::uint32_t>(tbytes.size()));
    offset += static_cast<std::uint32_t>((tbytes.size() + 3U) & ~std::size_t{3U});
  }
  for (const auto& [_, tbytes] : tables) {
    out.data.insert(out.data.end(), tbytes.begin(), tbytes.end());
    out.pad4();
  }
  return out.data;
}

}  // namespace

TEST(lua_vector_dsl, VectorPathPosTanMultiContourAndTrimDashRaster) {
  // 1. Straight horizontal + diagonal path arc-length and tangent angle precision.
  const auto line_res = VectorPath::from_svg_string("M 10 20 L 110 20");
  ASSERT_TRUE(line_res.has_value());
  const VectorPath& line_p = line_res.value();
  EXPECT_TRUE(line_p.valid());
  EXPECT_NEAR(line_p.total_length(), 100.0F, 1e-3F);

  const auto pt_mid = line_p.pos_tan(0.5F);
  ASSERT_TRUE(pt_mid.has_value());
  EXPECT_NEAR(pt_mid->x, 60.0F, 1e-2F);
  EXPECT_NEAR(pt_mid->y, 20.0F, 1e-2F);
  EXPECT_NEAR(pt_mid->degrees, 0.0F, 1e-2F);

  const auto diag_res = VectorPath::from_svg_string("M 0 0 L 100 100");
  ASSERT_TRUE(diag_res.has_value());
  EXPECT_NEAR(diag_res.value().total_length(), std::sqrt(20000.0F), 1e-2F);
  const auto diag_pt = diag_res.value().pos_tan(0.5F);
  ASSERT_TRUE(diag_pt.has_value());
  EXPECT_NEAR(diag_pt->x, 50.0F, 0.1F);
  EXPECT_NEAR(diag_pt->y, 50.0F, 0.1F);
  EXPECT_NEAR(diag_pt->degrees, 45.0F, 0.1F);

  // 2. Symmetric Cubic Bezier arch: apex at progress=0.5 must have horizontal tangent (0 degrees).
  const auto bez_res = VectorPath::from_svg_string("M 0 100 C 50 0, 150 0, 200 100");
  ASSERT_TRUE(bez_res.has_value());
  EXPECT_TRUE(bez_res.value().total_length() > 200.0F);
  const auto bez_mid = bez_res.value().pos_tan(0.5F);
  ASSERT_TRUE(bez_mid.has_value());
  EXPECT_NEAR(bez_mid->x, 100.0F, 0.5F);
  EXPECT_NEAR(bez_mid->degrees, 0.0F, 0.5F);

  // 3. Multi-contour cumulative arc-length addressing across 2 sub-paths (100px + 100px = 200px).
  const auto multi_res = VectorPath::from_svg_string("M 0 0 L 100 0 M 20 50 L 20 150");
  ASSERT_TRUE(multi_res.has_value());
  EXPECT_NEAR(multi_res.value().total_length(), 200.0F, 1e-2F);
  const auto c1_pt = multi_res.value().pos_tan(0.25F);
  const auto c2_pt = multi_res.value().pos_tan(0.75F);
  ASSERT_TRUE(c1_pt.has_value());
  ASSERT_TRUE(c2_pt.has_value());
  EXPECT_NEAR(c1_pt->x, 50.0F, 0.1F);
  EXPECT_NEAR(c1_pt->y, 0.0F, 0.1F);
  EXPECT_NEAR(c1_pt->degrees, 0.0F, 0.1F);
  EXPECT_NEAR(c2_pt->x, 20.0F, 0.1F);
  EXPECT_NEAR(c2_pt->y, 100.0F, 0.1F);
  EXPECT_NEAR(c2_pt->degrees, 90.0F, 0.1F);

  // Invalid SVG path strings rejected cleanly.
  EXPECT_FALSE(VectorPath::from_svg_string("").has_value());
  EXPECT_FALSE(VectorPath::from_svg_string("NOT_A_PATH ???").has_value());

  // 4. Trim (including zero-length skip, normal [0, 0.5], wrap-around offset=0.75) + Dash compose.
  const auto hpath = VectorPath::from_svg_string("M 10 16 L 110 16").value();
  auto raster_stroke = [&](VectorTrimSpec trim, std::vector<float> dash = {}) {
    VectorSceneBuilder b(120.0F, 32.0F);
    VectorPaint p;
    p.stroke = true;
    p.stroke_width = 8.0F;
    p.stroke_cap = VectorStrokeCap::round;
    p.color = VectorColor4f{1.0F, 1.0F, 1.0F, 1.0F};
    p.trim = trim;
    p.stroke_dasharray = std::move(dash);
    b.draw_path(hpath, p);
    const VectorScene sc = b.finish();
    std::vector<std::uint8_t> rgba(std::size_t{120} * 32U * 4U, 0U);
    if (!sc.rasterize_cpu(rgba.data(), 120U, 32U, 0U, PixelFormat::rgba8)) {
      ::yacut::test::report_failure(__FILE__, __LINE__, "rasterize_cpu failed", false);
    }
    return rgba;
  };

  // Zero-span trim {0.3, 0.3} must skip drawing completely (zero round-cap dot leakage!).
  const auto empty_px = raster_stroke(VectorTrimSpec{0.3F, 0.3F, 0.0F});
  EXPECT_EQ(count_non_transparent_rgba8(empty_px, 1U), std::size_t{0});

  // Normal trim {0.0, 0.5}: left side (x=35, y=16) lit, right side (x=85, y=16) transparent.
  const auto half_px = raster_stroke(VectorTrimSpec{0.0F, 0.5F, 0.0F});
  EXPECT_GT(half_px[(16U * 120U + 35U) * 4U + 3U], 240U);
  EXPECT_EQ(half_px[(16U * 120U + 85U) * 4U + 3U], 0U);

  // Wrap-around trim {0.0, 0.5, offset = 0.75}: covers [0.75..1.0] (x=98) AND [0.0..0.25] (x=22),
  // while middle (x=60, progress=0.5) stays completely unlit!
  const auto wrap_px = raster_stroke(VectorTrimSpec{0.0F, 0.5F, 0.75F});
  EXPECT_GT(wrap_px[(16U * 120U + 22U) * 4U + 3U], 240U);
  EXPECT_GT(wrap_px[(16U * 120U + 98U) * 4U + 3U], 240U);
  EXPECT_EQ(wrap_px[(16U * 120U + 60U) * 4U + 3U], 0U);

  // Odd-count dasharray {16} auto-repeats to {16, 16} and composes after trim {0.0, 0.5}.
  // (Gap 16px > 2 * 4px round-cap radius so distinct gaps remain visible!)
  const auto dashed_px = raster_stroke(VectorTrimSpec{0.0F, 0.5F, 0.0F}, {16.0F});
  const std::size_t solid_half_cov = count_non_transparent_rgba8(half_px);
  const std::size_t dashed_cov = count_non_transparent_rgba8(dashed_px);
  EXPECT_GT(dashed_cov, std::size_t{40});
  EXPECT_LT(dashed_cov, solid_half_cov);
}

TEST(lua_vector_dsl, ProceduralBrushesSkslCacheNoiseAndHdrGradientsCpuAndGpu) {
  VectorShader::clear_runtime_sksl_cache();
  EXPECT_EQ(VectorShader::runtime_sksl_cache_size(), std::size_t{0});

  // 1. SkSL compile cache hit accounting, uniform reflection (float, vec4, int, layout(color)),
  //    and nested Perlin noise child shader via Lua `canvas.shader` + `canvas.noise`.
  constexpr std::string_view kBrushLua = R"lua(
    function eval(sys, p)
      local turb = canvas.noise({
        kind = "turbulence",
        freq = 0.04,
        octaves = 4,
        seed = 13.0,
        tile_w = 64,
        tile_h = 64
      })
      local frac = canvas.noise({
        kind = "fractal",
        freq_x = 0.03,
        freq_y = 0.06,
        octaves = 3,
        seed = 5.0
      })

      local sksl = [[
        uniform float u_gain;
        uniform int u_mode;
        uniform vec4 u_hdr_emit;
        layout(color) uniform vec4 u_tint;
        uniform shader u_noise;

        half4 main(float2 xy) {
          half4 n = u_noise.eval(xy);
          float stripe = (u_mode == 1) ? (0.5 + 0.5 * sin(xy.x * 0.25)) : 1.0;
          vec3 rgb = u_hdr_emit.rgb * u_gain * stripe + vec3(n.rgb) * 0.25 + u_tint.rgb * 0.1;
          return half4(half3(rgb), 1.0);
        }
      ]]

      local brush = canvas.shader(sksl, {
        u_gain = p.gain,
        u_mode = 1,
        u_hdr_emit = { 3.0, 1.4, 0.35, 1.0 },
        u_tint = "#38BDF8"
      }, {
        u_noise = turb
      }):with_transform({ x = 4, y = 2, scale = 1.25, rotate = 15 })

      local lin_hdr = canvas.linear_gradient(0, 0, 64, 0, {
        { 0.0, { 3.2, 1.1, 0.2, 1.0 } },
        { 1.0, { 0.4, 2.6, 3.8, 1.0 } }
      }, { tile = "clamp" })

      local rad_hdr = canvas.radial_gradient(96, 32, 24, {
        { 0.0, { 2.8, 2.2, 0.5, 1.0 } },
        { 1.0, "#0F172AFF" }
      })

      local swp_hdr = canvas.sweep_gradient(32, 96, {
        { 0.0, { 2.4, 0.5, 3.1, 1.0 } },
        { 1.0, { 1.8, 2.7, 0.4, 1.0 } }
      }, { start_angle = 0, end_angle = 360 })

      return canvas.render(128, 128, function(c)
        c:draw_rect({ 0, 0, 64, 32 }, { shader = lin_hdr })
        c:draw_rect({ 0, 32, 64, 32 }, { fill_shader = brush })
        c:draw_circle(96, 32, 24, { shader = rad_hdr })
        c:draw_rect({ 0, 64, 64, 64 }, { shader = swp_hdr })
        c:draw_rect({ 64, 64, 64, 64 }, { shader = frac })
      end)
    end
  )lua";

  const EffectPackage pkg = compile_pure_lua_generator(
      std::string(kBrushLua),
      {EffectParamDecl{.name = "gain", .type = AnimValueType::f64, .default_value = 1.0}},
      EffectViewBox{128U, 128U});
  // Note: compile_pure_lua_generator already ran 1 probe evaluation compiling the SkSL once!
  EXPECT_EQ(VectorShader::runtime_sksl_cache_size(), std::size_t{1});
  EXPECT_EQ(VectorShader::runtime_sksl_compile_count(), std::uint64_t{1});

  LuaEffectParamEvaluator evaluator;
  const SystemUniforms sys{.progress = 0.25F, .duration_sec = 2.0F, .width = 128.0F, .height = 128.0F};
  const auto plan1 = evaluator.evaluate(pkg, sys, {NamedEvaluatedArg{"gain", 1.0}}, true);
  const auto plan2 = evaluator.evaluate(pkg, sys, {NamedEvaluatedArg{"gain", 1.2}}, true);
  ASSERT_TRUE(plan1.has_value());
  ASSERT_TRUE(plan2.has_value());
  // Subsequent evaluations with identical SkSL source hit the SHA-256 compile cache (0 new compiles!).
  EXPECT_EQ(VectorShader::runtime_sksl_compile_count(), std::uint64_t{1});
  EXPECT_GE(VectorShader::runtime_sksl_cache_hit_count(), std::uint64_t{2});

  ASSERT_EQ(plan1.value().passes.size(), std::size_t{1});
  const auto& pass = plan1.value().passes[0];
  EXPECT_EQ(pass.kind, PassKind::vector_canvas);
  ASSERT_TRUE(pass.vector_scene != nullptr);

  // 2. Verify RGBA16F CPU rasterization preserves > 1.0 HDR values across Linear/Radial/Sweep/SkSL!
  std::vector<std::uint16_t> cpu_f16(std::size_t{128} * 128U * 4U, 0U);
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(
      pass.vector_scene, pass.vector_source_width, pass.vector_source_height,
      reinterpret_cast<std::uint8_t*>(cpu_f16.data()), 128U, 128U, std::size_t{128} * 8U,
      PixelFormat::rgba16f));

  // Linear gradient near left (x=4, y=16) has R > 2.8; near right (x=60, y=16) has B > 3.2!
  const RgbaFloatPixel lin_left = sample_rgba16f(cpu_f16, 128U, 4U, 16U);
  const RgbaFloatPixel lin_right = sample_rgba16f(cpu_f16, 128U, 60U, 16U);
  EXPECT_GT(lin_left.r, 2.8F);
  EXPECT_GT(lin_right.b, 3.2F);

  // Radial gradient center (x=96, y=32) has R > 2.5, G > 1.9!
  const RgbaFloatPixel rad_center = sample_rgba16f(cpu_f16, 128U, 96U, 32U);
  EXPECT_GT(rad_center.r, 2.5F);
  EXPECT_GT(rad_center.g, 1.9F);

  // Sweep gradient quadrant (x=48, y=96) has super-white HDR energy > 1.5!
  const RgbaFloatPixel swp_px = sample_rgba16f(cpu_f16, 128U, 48U, 96U);
  EXPECT_GT(std::max({swp_px.r, swp_px.g, swp_px.b}), 1.5F);

  // SkSL + nested turbulence brush region (y=32..63, x=0..63) has peak R > 1.5!
  float max_sksl_r = 0.0F;
  for (std::uint32_t y = 34U; y < 62U; ++y) {
    for (std::uint32_t x = 2U; x < 62U; ++x) {
      max_sksl_r = std::max(max_sksl_r, sample_rgba16f(cpu_f16, 128U, x, y).r);
    }
  }
  EXPECT_GT(max_sksl_r, 1.5F);

  // Perlin fractal noise region (x=64..127, y=64..127) has spatially varying non-zero pixels.
  float min_noise_g = 10.0F;
  float max_noise_g = 0.0F;
  for (std::uint32_t y = 68U; y < 124U; ++y) {
    for (std::uint32_t x = 68U; x < 124U; ++x) {
      const float g = sample_rgba16f(cpu_f16, 128U, x, y).g;
      min_noise_g = std::min(min_noise_g, g);
      max_noise_g = std::max(max_noise_g, g);
    }
  }
  EXPECT_GT(max_noise_g, 0.1F);
  EXPECT_GT(max_noise_g - min_noise_g, 0.05F);

  // 3. Verify native GPU IVectorRenderer RGBA16F output preserves > 1.0 HDR values without clamping!
#if defined(__APPLE__) && YACUT_HAS_METAL && YACUT_HAS_FFMPEG
  {
    yacut::platform::apple::MetalRenderer metal_renderer;
    if (metal_renderer.valid() && metal_renderer.vector_renderer() != nullptr) {
      yacut::hal::VectorRenderRequest req{};
      req.scene = pass.vector_scene;
      req.source_width = pass.vector_source_width;
      req.source_height = pass.vector_source_height;
      req.output = yacut::hal::TextureDescriptor{
          yacut::hal::TextureKind::cpu_buffer, PixelFormat::rgba16f, 128U, 128U};
      req.output_color = yacut::hal::ColorInfo{
          yacut::hal::ColorPrimaries::bt709,
          yacut::hal::TransferFunction::linear,
          yacut::hal::MatrixCoefficients::identity,
          yacut::hal::ColorRange::full,
          yacut::hal::BitDepth::float16,
          yacut::hal::AlphaMode::premultiplied,
      };
      req.clear_transparent = true;

      auto gpu_res = yacut::core::sync_wait(
          metal_renderer.vector_renderer()->render(req, yacut::core::VideoToken{}));
      ASSERT_TRUE(gpu_res.has_value());
      const auto* gpu_tex = gpu_res.value().frame.as<yacut::hal::GpuTexture>();
      ASSERT_TRUE(gpu_tex != nullptr && gpu_tex->native_texture != nullptr);
      const auto* gpu_half = static_cast<const std::uint16_t*>(gpu_tex->native_texture);
      std::vector<std::uint16_t> gpu_vec(gpu_half, gpu_half + std::size_t{128} * 128U * 4U);

      EXPECT_GT(sample_rgba16f(gpu_vec, 128U, 4U, 16U).r, 2.8F);
      EXPECT_GT(sample_rgba16f(gpu_vec, 128U, 60U, 16U).b, 3.2F);
      EXPECT_GT(sample_rgba16f(gpu_vec, 128U, 96U, 32U).r, 2.5F);
    }
  }
#endif

#if defined(YACUT_TEST_HAS_VULKAN)
  {
    yacut::platform::vulkan::VulkanRenderer vk_renderer;
    if (vk_renderer.valid() && vk_renderer.vector_renderer() != nullptr) {
      yacut::hal::VectorRenderRequest req{};
      req.scene = pass.vector_scene;
      req.source_width = pass.vector_source_width;
      req.source_height = pass.vector_source_height;
      req.output = yacut::hal::TextureDescriptor{
          yacut::hal::TextureKind::cpu_buffer, PixelFormat::rgba16f, 128U, 128U};
      req.output_color = yacut::hal::ColorInfo{
          yacut::hal::ColorPrimaries::bt709,
          yacut::hal::TransferFunction::linear,
          yacut::hal::MatrixCoefficients::identity,
          yacut::hal::ColorRange::full,
          yacut::hal::BitDepth::float16,
          yacut::hal::AlphaMode::premultiplied,
      };
      req.clear_transparent = true;

      auto gpu_res = yacut::core::sync_wait(
          vk_renderer.vector_renderer()->render(req, yacut::core::VideoToken{}));
      ASSERT_TRUE(gpu_res.has_value());
      ASSERT_TRUE(gpu_res.value().frame.valid());

      // Probe linear RGBA16F HDR values (> 1.0) on Vulkan without dereferencing native_texture
      // (which is a VulkanTexture*, not a CPU pixel buffer): scale by 0.2x into [0, 1] linear
      // via the Vulkan compositor, read back to linear BGRA8, and recover * 5.0.
      yacut::hal::RenderLayer probe_layer{};
      probe_layer.texture = gpu_res.value().frame;
      probe_layer.opacity = 0.2F;
      yacut::hal::RenderRequest probe_req{};
      probe_req.layers = std::span<const yacut::hal::RenderLayer>(&probe_layer, 1U);
      probe_req.output = yacut::hal::TextureDescriptor{
          yacut::hal::TextureKind::native_texture, PixelFormat::rgba16f, 128U, 128U};
      probe_req.output_color = req.output_color;
      probe_req.clear_transparent = true;
      auto probed = yacut::core::sync_wait(
          vk_renderer.render(probe_req, yacut::core::VideoToken{}));
      ASSERT_TRUE(probed.has_value());

      std::vector<std::uint8_t> rb_bgra(std::size_t{128} * 128U * 4U, 0U);
      yacut::hal::ReadbackTarget rb{};
      rb.data = rb_bgra.data();
      rb.stride = 128U * 4U;
      rb.width = 128U;
      rb.height = 128U;
      rb.format = PixelFormat::bgra8;
      rb.output_color = yacut::hal::ColorInfo{
          yacut::hal::ColorPrimaries::bt709,
          yacut::hal::TransferFunction::linear,
          yacut::hal::MatrixCoefficients::identity,
          yacut::hal::ColorRange::full,
          yacut::hal::BitDepth::bit8,
          yacut::hal::AlphaMode::premultiplied,
      };
      ASSERT_TRUE(vk_renderer.context().readback(probed.value().frame, rb).ok());

      auto sample_vk_hdr = [&](std::uint32_t x, std::uint32_t y) -> std::array<float, 3> {
        const std::size_t idx = (static_cast<std::size_t>(y) * 128U + x) * 4U;
        return {
            (static_cast<float>(rb_bgra[idx + 2U]) / 255.0F) * 5.0F,
            (static_cast<float>(rb_bgra[idx + 1U]) / 255.0F) * 5.0F,
            (static_cast<float>(rb_bgra[idx + 0U]) / 255.0F) * 5.0F,
        };
      };
      // 软件 Vulkan（lavapipe / llvmpipe）在 RGBA16F→BGRA8 回读链路上会把结果量化到
      // 8-bit，> 1.0 的 HDR 能量无法保真；因此精度断言只在硬件 GPU 上执行，软件设备
      // 仅校验渲染产出非空，仍保留 Vulkan 路径的冒烟覆盖。
      const bool software_vk = vk_renderer.vulkan_context().is_software_device();
      const float lin_left_hdr = sample_vk_hdr(4U, 16U)[0];
      const float lin_right_hdr = sample_vk_hdr(60U, 16U)[2];
      const float rad_center_hdr = sample_vk_hdr(96U, 32U)[0];
      if (software_vk) {
        EXPECT_GT(lin_left_hdr + lin_right_hdr + rad_center_hdr, 0.0F);
      } else {
        EXPECT_GT(lin_left_hdr, 2.8F);
        EXPECT_GT(lin_right_hdr, 3.2F);
        EXPECT_GT(rad_center_hdr, 2.5F);
      }
      vk_renderer.reset_pools();
    }
  }
#endif

  // 4. SkSL syntax error & uniform dimension/unknown-name diagnostics.
  std::string err_text;
  const auto bad_sksl = VectorShader::make_runtime_sksl("half4 main(float2 p) { SYNTAX_ERR }", {},
                                                        {}, &err_text);
  EXPECT_FALSE(bad_sksl.has_value());
  EXPECT_EQ(bad_sksl.error(), ErrorCode::invalid_argument);
  EXPECT_FALSE(err_text.empty());

  err_text.clear();
  const VectorSkslUniformValue bad_dim_u{.name = "u_vec", .floats = {1.0F, 2.0F}};
  const auto bad_dim = VectorShader::make_runtime_sksl(
      "uniform vec4 u_vec; half4 main(float2 p) { return half4(u_vec); }",
      std::span<const VectorSkslUniformValue>(&bad_dim_u, 1U), {}, &err_text);
  EXPECT_FALSE(bad_dim.has_value());
  EXPECT_EQ(bad_dim.error(), ErrorCode::invalid_argument);
  EXPECT_TRUE(err_text.find("u_vec") != std::string::npos);
}

TEST(lua_vector_dsl, FframesResearchModeAAndModeBExactSampleScripts) {
  LuaEffectParamEvaluator evaluator;

  // Mode A verbatim from docs/fframes_and_skia_vector_research.md §6.2:
  constexpr std::string_view kModeAScript = R"lua(
function eval(sys, p)
  local t = sys.time_sec
  local x = anim.timeline(t, {
    { at = { 0.0, 0.45 }, from = -320, to = 72, easing = anim.spring{ mass = 1, stiffness = 200, damping = 18 } },
    { at = { 2.4, 2.80 }, from = 72,   to = -320, easing = "ease_in_cubic" },
  })
  local wrapped = text.break_lines(p.title, 420, { font_size = 34, font_weight = 700 })
  local card_h = #wrapped.lines * 44 + 32

  return svg.render(string.format([[
    <svg viewBox="0 0 1280 720">
      <g transform="translate(%.2f, 520)">
        <rect width="468" height="%d" rx="16" fill="#0F172AE6" stroke="#38BDF8" stroke-width="2"/>
        <text x="24" y="46" fill="#F8FAFC" font-size="34" font-weight="700">%s</text>
      </g>
    </svg>
  ]], x, card_h, svg.escape(wrapped.lines[1].text)))
end
  )lua";

  const EffectPackage mode_a_pkg = compile_pure_lua_generator(
      std::string(kModeAScript),
      {EffectParamDecl{
          .name = "title",
          .type = AnimValueType::string,
          .default_value = std::string("R&D <GPU> \"Skia\" 'Vector' Breaking Into Multiple Lines"),
      }});

  // Evaluate Mode A at t = 1.0s (progress = 1.0 / 3.0, settled at x = 72, y = 520):
  const auto plan_a = evaluator.evaluate(
      mode_a_pkg,
      SystemUniforms{.progress = 1.0F / 3.0F, .duration_sec = 3.0F, .width = 1280.0F, .height = 720.0F},
      {}, true);
  ASSERT_TRUE(plan_a.has_value());
  ASSERT_EQ(plan_a.value().passes.size(), std::size_t{1});
  EXPECT_EQ(plan_a.value().passes[0].kind, PassKind::vector_canvas);
  EXPECT_NEAR(plan_a.value().passes[0].vector_source_width, 1280.0F, 1e-3F);
  EXPECT_NEAR(plan_a.value().passes[0].vector_source_height, 720.0F, 1e-3F);

  std::vector<std::uint8_t> mode_a_rgba(std::size_t{320} * 180U * 4U, 0U);
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(
      plan_a.value().passes[0].vector_scene, 1280.0F, 720.0F, mode_a_rgba.data(), 320U, 180U, 0U,
      PixelFormat::rgba8));
  EXPECT_GT(count_non_transparent_rgba8(mode_a_rgba), std::size_t{500});
  // Interior of card rect (source x=440, y=580 -> 320x180 pixel (110, 145)) must honor CSS4
  // 8-digit hex fill="#0F172AE6" (alpha ~ 0xE6 = 230, premul dark slate RGB ~ (14, 21, 38)).
  {
    const std::size_t card_px = (std::size_t{145} * 320U + 110U) * 4U;
    EXPECT_NEAR(mode_a_rgba[card_px + 3U], 230, 6);
    EXPECT_NEAR(mode_a_rgba[card_px + 0U], 14, 4);
    EXPECT_NEAR(mode_a_rgba[card_px + 1U], 21, 4);
    EXPECT_NEAR(mode_a_rgba[card_px + 2U], 38, 4);
  }

  // Mode B verbatim from docs/fframes_and_skia_vector_research.md §6.2:
  constexpr std::string_view kModeBScript = R"lua(
function eval(sys, p)
  local t = sys.time_sec
  local draw_p = anim.interpolate(t, { 0.0, 0.45 }, { 0.0, 1.0 }, { easing = "ease_out_cubic" })
  local pop_scale = anim.spring(math.max(0.0, t - 0.35), { mass = 1.0, stiffness = 260, damping = 15 })

  return canvas.render(function(c)
    -- 1. 用标准 SVG Path 定义弯折指引线，按 draw_p 描边生长（属性名直接兼容标准 SVG）
    local arrow_curve = canvas.path("M 36 210 C 90 90, 180 65, 290 72")
    c:draw_path(arrow_curve, {
      stroke = p.accent_color, stroke_width = 6, stroke_linecap = "round",
      trim = { 0.0, draw_p },
      shadow = { dx = 0, dy = 4, blur = 10, color = "#00000066" }
    })

    -- 2. 用 SkPathMeasure 取当前生长末端的精确坐标与切线角度，绘制箭头尖
    if draw_p > 0.02 then
      local tip_x, tip_y, tip_deg = arrow_curve:pos_tan(draw_p)
      c:with_transform({ x = tip_x, y = tip_y, rotate = tip_deg }, function()
        c:draw_path(canvas.path("M -16 -9 L 2 0 L -16 9"), {
          stroke = p.accent_color, stroke_width = 6, stroke_linecap = "round", stroke_linejoin = "round"
        })
      end)
    end

    -- 3. 先测量文字真实宽度，再以弹簧曲线弹出自适应圆角标签卡
    if pop_scale > 0.001 then
      local tm = text.measure(p.label, { font_size = 30, font_weight = 700 })
      local pad_x, pad_y = 20, 12
      local box_w, box_h = tm.width + pad_x * 2, tm.height + pad_y * 2
      c:with_transform({ x = 308, y = 72, scale = pop_scale, anchor = { 0, 0.5 } }, function()
        c:draw_rrect({ 0, -box_h * 0.5, box_w, box_h }, 14, {
          fill = "#14161CE6", stroke = p.accent_color, stroke_width = 2
        })
        c:draw_text(p.label, pad_x, tm.baseline_centered, {
          font_size = 30, font_weight = 700, fill = "#FFFFFFFF"
        })
      end)
    end
  end)
end
  )lua";

  const EffectPackage mode_b_pkg = compile_pure_lua_generator(
      std::string(kModeBScript),
      {
          EffectParamDecl{
              .name = "accent_color",
              .type = AnimValueType::string,
              .default_value = std::string("#38BDF8"),
          },
          EffectParamDecl{
              .name = "label",
              .type = AnimValueType::string,
              .default_value = std::string("Zero-Copy HDR"),
          },
      },
      EffectViewBox{640U, 280U});

  // At t = 0.0s: draw_p == 0, pop_scale == 0 -> empty canvas!
  // At t = 0.25s: arrow partially grown, label capsule not popped yet!
  // At t = 0.85s: full arrow + popped capsule with crisp SkTextBlob label!
  auto eval_mode_b_cov = [&](float time_sec) -> std::size_t {
    const auto plan = evaluator.evaluate(
        mode_b_pkg,
        SystemUniforms{.progress = time_sec / 2.0F, .duration_sec = 2.0F, .width = 640.0F, .height = 280.0F},
        {}, true);
    if (!plan.has_value()) {
      ::yacut::test::report_failure(__FILE__, __LINE__, "eval_mode_b plan failed", false);
      return std::size_t{0};
    }
    std::vector<std::uint8_t> rgba(std::size_t{320} * 140U * 4U, 0U);
    if (!VectorScene::rasterize_opaque_cpu(
            plan.value().passes[0].vector_scene, 640.0F, 280.0F, rgba.data(), 320U, 140U, 0U,
            PixelFormat::rgba8)) {
      ::yacut::test::report_failure(__FILE__, __LINE__, "rasterize_opaque_cpu failed", false);
    }
    return count_non_transparent_rgba8(rgba);
  };

  const std::size_t cov_t0 = eval_mode_b_cov(0.0F);
  const std::size_t cov_t025 = eval_mode_b_cov(0.25F);
  const std::size_t cov_t085 = eval_mode_b_cov(0.85F);
  EXPECT_EQ(cov_t0, std::size_t{0});
  EXPECT_GT(cov_t025, std::size_t{100});
  EXPECT_GT(cov_t085, cov_t025 + std::size_t{600});
}

TEST(lua_vector_dsl, DeclarativeSvgStyleOverridesAndPackageSvgAssetsAndCaching) {
  constexpr std::string_view kRawSvg = R"svg(
    <svg viewBox="0 0 120 60">
      <style>
        .line_cls { stroke: #FF0000; stroke-width: 8; fill: none; }
      </style>
      <path id="main_line" class="line_cls" style="stroke: #FF0000" d="M 10 20 L 110 20"/>
      <rect id="badge" x="10" y="34" width="40" height="18" fill="#00FF00"/>
    </svg>
  )svg";

  // 1. Override #main_line stroke to pure Blue (#0000FF), hide #badge, and trim stroke to [0, 0.5].
  SvgStyleOverrides ov;
  ov.trim_start = 0.0F;
  ov.trim_end = 0.5F;
  ov.by_id["#main_line"] = SvgNodeOverride{.stroke = std::string("#0000FF")};
  ov.by_id["badge"] = SvgNodeOverride{.visible = false};

  const std::string rewritten = yacut::vector::apply_svg_style_overrides(kRawSvg, ov);
  const auto doc = yacut::vector::SvgDocument::parse(rewritten);
  ASSERT_TRUE(doc.has_value());
  std::vector<std::uint8_t> rgba(std::size_t{120} * 60U * 4U, 0U);
  ASSERT_TRUE(VectorScene::from_svg(doc.value()).rasterize_cpu(rgba.data(), 120U, 60U, 0U,
                                                               PixelFormat::rgba8));

  // Left half of #main_line (x=30, y=20) is Blue (R=0, G=0, B=255), right half (x=90, y=20) trimmed!
  const std::size_t left_off = (std::size_t{20} * 120U + 30U) * 4U;
  EXPECT_EQ(rgba[left_off + 0U], 0U);
  EXPECT_EQ(rgba[left_off + 1U], 0U);
  EXPECT_EQ(rgba[left_off + 2U], 255U);
  EXPECT_EQ(rgba[left_off + 3U], 255U);
  EXPECT_EQ(rgba[(20U * 120U + 90U) * 4U + 3U], 0U);
  // Hidden #badge (x=25, y=42) is transparent!
  EXPECT_EQ(rgba[(42U * 120U + 25U) * 4U + 3U], 0U);

  // 2. InlineEffectSpec::svgs + svg.asset + c:draw_svg_asset + svg.cache / canvas.cache O(1) reuse.
  constexpr std::string_view kCacheAndAssetLua = R"lua(
    function eval(sys, p)
      local build_calls = 0
      local bg = svg.cache("static_bg", function()
        build_calls = build_calls + 1
        return '<svg viewBox="0 0 100 100"><rect width="100" height="100" fill="#1E293B"/></svg>'
      end)
      local grid = canvas.cache("static_grid", 100, 100, function(c)
        build_calls = build_calls + 10
        c:draw_line(0, 50, 100, 50, { stroke = "#38BDF8", width = 4 })
      end)
      local logo = svg.asset("logo.svg")
      assert(logo:width() == 40 and logo:height() == 40)

      -- If p.expect_cached is true, neither builder closure may run on this frame!
      if p.expect_cached and build_calls ~= 0 then
        error("cache miss when cache hit was expected")
      end

      return canvas.render(100, 100, function(c)
        c:draw_scene(bg)
        c:draw_scene(grid, 0, 0)
        c:draw_svg_asset("logo.svg", { 30, 30, 40, 40 })
      end)
    end
  )lua";

  const EffectPackage asset_pkg = compile_pure_lua_generator(
      std::string(kCacheAndAssetLua),
      {EffectParamDecl{.name = "expect_cached", .type = AnimValueType::boolean, .default_value = false}},
      EffectViewBox{100U, 100U},
      {{"logo.svg", R"svg(<svg viewBox="0 0 40 40"><circle cx="20" cy="20" r="16" fill="#22C55E"/></svg>)svg"}});

  LuaEffectParamEvaluator evaluator;
  const SystemUniforms sys{.progress = 0.5F, .duration_sec = 1.0F, .width = 100.0F, .height = 100.0F};
  ASSERT_TRUE(evaluator.evaluate(asset_pkg, sys, {NamedEvaluatedArg{"expect_cached", false}}, true)
                  .has_value());
  // Frame 2..4 with expect_cached=true MUST hit both svg.cache and canvas.cache (0 closure calls!).
  for (int f = 0; f < 3; ++f) {
    const auto cached_plan =
        evaluator.evaluate(asset_pkg, sys, {NamedEvaluatedArg{"expect_cached", true}}, true);
    ASSERT_TRUE(cached_plan.has_value());
  }
}

TEST(lua_vector_dsl, AnimModuleDeterminismSpringRegimesInterpolateStaggerAndNoise) {
  constexpr std::string_view kAnimAuditLua = R"lua(
    function eval(sys, p)
      -- 1. Spring regimes: t <= 0 returns `from`, underdamped overshoots > 1.0 when unclamped
      --    and never exceeds 1.0 when overshoot_clamping = true; critical & overdamped converge smoothly.
      assert(anim.spring(-0.5, { from = 10.0, to = 20.0 }) == 10.0)
      assert(anim.spring(0.0,  { from = 10.0, to = 20.0 }) == 10.0)

      local max_unclamped = 0.0
      local max_clamped = 0.0
      for i = 1, 40 do
        local ts = i * 0.025
        local u_val = anim.spring(ts, { mass = 1.0, stiffness = 300.0, damping = 10.0 })
        local c_val = anim.spring(ts, { mass = 1.0, stiffness = 300.0, damping = 10.0, overshoot_clamping = true })
        if u_val > max_unclamped then max_unclamped = u_val end
        if c_val > max_clamped then max_clamped = c_val end
      end
      assert(max_unclamped > 1.05)
      assert(max_clamped <= 1.0 + 1e-12)

      -- Critically damped (damping == 2 * sqrt(k * m) = 20 for m=1, k=100) & overdamped (damping=40)
      local crit = anim.spring(1.5, { mass = 1.0, stiffness = 100.0, damping = 20.0 })
      local over = anim.spring(1.5, { mass = 1.0, stiffness = 100.0, damping = 40.0 })
      assert(crit > 0.99 and crit <= 1.000001)
      assert(over > 0.90 and over <= 1.000001)

      -- 2. Timeline: before seg1, inside seg1, hold gap, inside seg2, after seg2
      local segs = {
        { at = { 1.0, 2.0 }, from = 10.0, to = 30.0, easing = "linear" },
        { at = { 3.0, 4.0 }, from = 30.0, to = 50.0, easing = "linear" },
      }
      assert(math.abs(anim.timeline(0.2, segs) - 10.0) < 1e-9)
      assert(math.abs(anim.timeline(0.2, segs, -5.0) - (-5.0)) < 1e-9)
      assert(math.abs(anim.timeline(1.5, segs) - 20.0) < 1e-9)
      assert(math.abs(anim.timeline(2.5, segs) - 30.0) < 1e-9)
      assert(math.abs(anim.timeline(3.5, segs) - 40.0) < 1e-9)
      assert(math.abs(anim.timeline(9.0, segs) - 50.0) < 1e-9)

      -- 3. Multi-range Remotion interpolate + clamp / extend / identity
      assert(math.abs(anim.interpolate(0.25, { 0.0, 0.5, 1.0 }, { 0.0, 100.0, 20.0 }) - 50.0) < 1e-9)
      assert(math.abs(anim.interpolate(0.75, { 0.0, 0.5, 1.0 }, { 0.0, 100.0, 20.0 }) - 60.0) < 1e-9)
      assert(math.abs(anim.interpolate(-1.0, { 0.0, 1.0 }, { 10.0, 20.0 }) - 10.0) < 1e-9)
      assert(math.abs(anim.interpolate(-1.0, { 0.0, 1.0 }, { 10.0, 20.0 }, { extrapolate = "extend" }) - 0.0) < 1e-9)
      assert(math.abs(anim.interpolate(5.0,  { 0.0, 1.0 }, { 10.0, 20.0 }, { extrapolate_right = "identity" }) - 5.0) < 1e-9)

      -- 4. Stagger, Bezier, and all named easing functions
      assert(anim.stagger(1, 4, 0.0, 0.5) == 0.0)
      assert(anim.stagger(4, 4, 1.0, 0.5) == 1.0)
      assert(anim.stagger(1, 4, 0.4, 0.5) > anim.stagger(4, 4, 0.4, 0.5))

      local bz = anim.bezier(0.25, 0.1, 0.25, 1.0)
      assert(math.abs(bz(0.5) - anim.bezier(0.25, 0.1, 0.25, 1.0, 0.5)) < 1e-12)
      assert(anim.ease_out_back(0.7) > 1.0)
      assert(anim.ease_in_out_quint(0.5) > 0.49 and anim.ease_in_out_quint(0.5) < 0.51)

      -- 5. Deterministic hash & continuous 2D gradient noise
      for i = 1, 32 do
        local h1 = anim.hash(i, 42)
        local h2 = anim.hash(i, 42)
        assert(h1 == h2 and h1 >= 0.0 and h1 < 1.0)
      end
      local n_a = anim.noise2d(sys.time_sec * 1.7, 2.35, 99)
      local n_b = anim.noise2d(sys.time_sec * 1.7 + 0.001, 2.35, 99)
      assert(n_a >= -1.0 and n_a <= 1.0)
      assert(math.abs(n_a - n_b) < 0.05)

      local sample = anim.spring(sys.time_sec, { mass = 1.2, stiffness = 210.0, damping = 16.0 }) + n_a
      return string.format('<svg viewBox="0 0 16 16"><rect width="%.6f" height="16" fill="#fff"/></svg>',
                           8.0 + sample * 2.0)
    end
  )lua";

  const EffectPackage pkg = compile_pure_lua_generator(std::string(kAnimAuditLua));
  LuaEffectParamEvaluator eval_a;
  LuaEffectParamEvaluator eval_b;

  // Seek forward on eval_a, backward on eval_b -> identical deterministic results at any timestamp!
  const SystemUniforms t_target{.progress = 0.37F, .duration_sec = 2.5F, .width = 64.0F, .height = 64.0F};
  ASSERT_TRUE(eval_a.evaluate(pkg, SystemUniforms{.progress = 0.1F, .duration_sec = 2.5F}, {}, true)
                  .has_value());
  const auto res_a = eval_a.evaluate(pkg, t_target, {}, true);
  ASSERT_TRUE(eval_b.evaluate(pkg, SystemUniforms{.progress = 0.9F, .duration_sec = 2.5F}, {}, true)
                  .has_value());
  const auto res_b = eval_b.evaluate(pkg, t_target, {}, true);
  ASSERT_TRUE(res_a.has_value());
  ASSERT_TRUE(res_b.has_value());

  std::vector<std::uint8_t> px_a(std::size_t{64} * 64U * 4U, 0U);
  std::vector<std::uint8_t> px_b(std::size_t{64} * 64U * 4U, 0U);
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(res_a.value().passes[0].vector_scene, 16.0F, 16.0F,
                                                px_a.data(), 64U, 64U, 0U, PixelFormat::rgba8));
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(res_b.value().passes[0].vector_scene, 16.0F, 16.0F,
                                                px_b.data(), 64U, 64U, 0U, PixelFormat::rgba8));
  EXPECT_EQ(px_a, px_b);
}

TEST(lua_vector_dsl, TextMeasureBreakLinesZeroDriftWithDrawTextAndColrGlyphs) {
  // 1. Verify text.measure & text.break_lines match c:draw_text (SkTextBlob) pixel bounds!
  constexpr std::string_view kTextAlignLua = R"lua(
    function eval(sys, p)
      local tm = text.measure("YACut Vector", { font_size = 40, font_weight = 700 })
      assert(tm.width > 80 and tm.height > 30 and tm.line_count == 1)
      assert(tm.ascent > 20 and tm.descent > 4)

      local wrapped = text.break_lines("Hello Skia Vector Engine Multi Line Wrapping", 180, {
        font_size = 28, font_weight = 600
      })
      assert(wrapped.line_count >= 2 and #wrapped.lines == wrapped.line_count)
      assert(wrapped.width > 60 and wrapped.width <= 185)

      return canvas.render(400, 200, function(c)
        -- Draw single-line text with top_left origin at (20, 30); pixels must stay inside
        -- [20 - 2 .. 20 + tm.width + 4] x [30 .. 30 + tm.height + 4]!
        c:draw_text("YACut Vector", 20, 30, {
          font_size = 40, font_weight = 700, origin = "top_left", fill = "#FFFFFFFF"
        })
      end)
    end
  )lua";

  const EffectPackage text_pkg =
      compile_pure_lua_generator(std::string(kTextAlignLua), {}, EffectViewBox{400U, 200U});
  LuaEffectParamEvaluator evaluator;
  const auto text_plan = evaluator.evaluate(
      text_pkg, SystemUniforms{.progress = 0.0F, .duration_sec = 1.0F, .width = 400.0F, .height = 200.0F},
      {}, true);
  ASSERT_TRUE(text_plan.has_value());

  std::vector<std::uint8_t> rgba(std::size_t{400} * 200U * 4U, 0U);
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(text_plan.value().passes[0].vector_scene, 400.0F,
                                                200.0F, rgba.data(), 400U, 200U, 0U,
                                                PixelFormat::rgba8));
  const PixelBoundingBox bbox = compute_alpha_bbox_rgba8(rgba, 400U, 200U, 24U);
  ASSERT_TRUE(bbox.valid);
  EXPECT_GE(bbox.min_x, 18U);
  EXPECT_LE(bbox.min_x, 26U);
  EXPECT_GE(bbox.min_y, 28U);
  EXPECT_GT(bbox.width(), 120U);
  EXPECT_GT(bbox.height(), 24U);

  // Also query exact measured width via a tiny uniform-echo shader package to assert 1:1 width match!
  InlineEffectSpec echo_spec;
  echo_spec.id = "com.yacut.test.text_measure_echo";
  echo_spec.kind = EffectKind::generator;
  echo_spec.glsl_source = R"glsl(#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;
layout(std140, set = 0, binding = 0) uniform Params {
  float u_measured_w;
  vec3 _pad;
};
void main() {
  frag_color = vec4(u_measured_w, v_uv.x, v_uv.y, 1.0);
}
)glsl";
  echo_spec.script_source = R"lua(
    function eval(sys, p)
      local tm = text.measure("YACut Vector", { font_size = 40, font_weight = 700 })
      return { u_measured_w = tm.width }
    end
  )lua";
  const auto echo_pkg = yacut::effect::compile_inline_effect_package(echo_spec);
  ASSERT_TRUE(echo_pkg.has_value());
  const auto echo_plan = evaluator.evaluate(echo_pkg.value(), SystemUniforms{}, {}, true);
  ASSERT_TRUE(echo_plan.has_value());
  const float measured_w = read_ubo_field<float>(echo_plan.value().passes[0].uniform_bytes, 0U);
  // Tight ink width of "YACut Vector" matches measured advance width within natural side-bearings!
  EXPECT_NEAR(static_cast<float>(bbox.width()), measured_w, 12.0F);

  // 2. Custom COLRv0 color font injected via set_font_snapshot renders full color in c:draw_text!
  yacut::text::FontRegistry colr_reg(yacut::text::FontDiscoveryMode::bundled_only);
  ASSERT_TRUE(colr_reg
                  .register_font_bytes("colr_test", build_colr_v0_test_ttf(), 0U,
                                       yacut::text::FontFallbackRole::latin)
                  .ok());
  evaluator.set_font_snapshot(colr_reg.clone_snapshot());

  const EffectPackage colr_pkg = compile_pure_lua_generator(
      R"lua(
        function eval(sys, p)
          return canvas.render(96, 96, function(c)
            c:draw_text("A", 12, 76, { font_asset = "colr_test", font_size = 64, fill = "#FFFFFFFF" })
          end)
        end
      )lua",
      {}, EffectViewBox{96U, 96U});
  const auto colr_plan = evaluator.evaluate(colr_pkg, SystemUniforms{.width = 96.0F, .height = 96.0F},
                                            {}, true);
  ASSERT_TRUE(colr_plan.has_value());
  std::vector<std::uint8_t> colr_rgba(std::size_t{96} * 96U * 4U, 0U);
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(colr_plan.value().passes[0].vector_scene, 96.0F,
                                                96.0F, colr_rgba.data(), 96U, 96U, 0U,
                                                PixelFormat::rgba8));
  bool saw_red = false;
  bool saw_green = false;
  for (std::size_t i = 0U; i < colr_rgba.size(); i += 4U) {
    if (colr_rgba[i + 3U] > 220U && colr_rgba[i + 0U] > 200U && colr_rgba[i + 1U] < 30U) {
      saw_red = true;
    }
    if (colr_rgba[i + 3U] > 220U && colr_rgba[i + 1U] > 200U && colr_rgba[i + 0U] < 30U) {
      saw_green = true;
    }
  }
  EXPECT_TRUE(saw_red);
  EXPECT_TRUE(saw_green);
  yacut::vector::clear_colr_typeface_cache();
}

TEST(lua_vector_dsl, DeepFrozenJsonReadOnlyProxyAndManifestRoundTrip) {
  constexpr std::string_view kJsonManifest = R"json({
    "schema_version": 1,
    "id": "com.yacut.generator.json_chart_test",
    "version": "1.0.0",
    "kind": "generator",
    "view_box": [640, 360],
    "script": { "engine": "lua54", "entry": "scripts/eval.lua", "function": "eval" },
    "params": [
      {
        "name": "series",
        "type": "json",
        "default": [
          { "label": "Q1", "val": 40 },
          { "label": "Q2", "val": 85 },
          { "label": "Q3", "val": 65 }
        ]
      },
      {
        "name": "config",
        "type": "json",
        "default": { "show_grid": true, "palette": ["#38BDF8", "#22C55E"] }
      }
    ]
  })json";

  const auto parsed1 = yacut::effect::parse_effect_manifest(kJsonManifest);
  ASSERT_TRUE(parsed1.has_value());
  ASSERT_TRUE(parsed1.value().view_box.has_value());
  EXPECT_EQ(parsed1.value().view_box->width, 640U);
  EXPECT_EQ(parsed1.value().view_box->height, 360U);
  ASSERT_EQ(parsed1.value().params.size(), std::size_t{2});
  EXPECT_TRUE(parsed1.value().params[0].is_json);
  EXPECT_FALSE(parsed1.value().params[0].animatable);

  // Round-trip serialize -> parse preserves is_json, view_box, and structured default!
  const std::string serialized = yacut::effect::serialize_effect_manifest_json(parsed1.value(), false);
  const auto parsed2 = yacut::effect::parse_effect_manifest(serialized);
  ASSERT_TRUE(parsed2.has_value());
  EXPECT_EQ(parsed2.value().params, parsed1.value().params);
  EXPECT_EQ(parsed2.value().view_box, parsed1.value().view_box);

  // Reject animatable: true on "type": "json".
  EXPECT_FALSE(yacut::effect::parse_effect_manifest(R"json({
    "schema_version": 1, "id": "bad.json.anim", "kind": "generator",
    "script": { "engine": "lua54", "entry": "scripts/eval.lua" },
    "params": [{ "name": "d", "type": "json", "default": {}, "animatable": true }]
  })json")
                   .has_value());

  EffectPackage pkg;
  pkg.manifest = parsed2.value();
  pkg.script_source = R"lua(
    function eval(sys, p)
      -- 1. #p.series (__len) and ipairs(p.series) (__index)
      assert(#p.series == 4)
      local sum = 0
      for i, item in ipairs(p.series) do
        sum = sum + item.val
      end
      assert(sum == 250)

      -- 2. pairs(p.config) (__pairs) and nested array proxy #p.config.palette
      local key_count = 0
      for k, v in pairs(p.config) do
        key_count = key_count + 1
      end
      assert(key_count == 2)
      assert(#p.config.palette == 2)

      -- 3. json.decode also returns a deep-frozen read-only proxy
      local decoded = json.decode('{"bars":[10,20,30]}')
      assert(#decoded.bars == 3 and decoded.bars[2] == 20)

      -- 4. Attempting to mutate top-level or nested sub-tables or pairs state MUST fail!
      assert(not pcall(function() p.series[1] = 0 end))
      assert(not pcall(function() p.series[1].val = 999 end))
      assert(not pcall(function() p.config.show_grid = false end))
      assert(not pcall(function() p.config.palette[1] = "#000" end))
      assert(not pcall(function() decoded.bars[1] = 99 end))
      local iter_fn, iter_state = pairs(p.config)
      assert(not pcall(function() iter_state.injected = 1 end))

      return canvas.render(function(c)
        for i, item in ipairs(p.series) do
          c:draw_rect({ (i - 1) * 80 + 20, 320 - item.val * 2, 48, item.val * 2 }, {
            fill = p.config.palette[((i - 1) % #p.config.palette) + 1]
          })
        end
      end)
    end
  )lua";
  pkg.sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

  LuaEffectParamEvaluator evaluator;
  const EvaluatedArgs custom_args{
      NamedEvaluatedArg{
          "series",
          EvaluatedValue{std::string(
              R"([{"label":"Q1","val":30},{"label":"Q2","val":70},{"label":"Q3","val":60},{"label":"Q4","val":90}])")},
      },
  };
  const auto plan = evaluator.evaluate(
      pkg, SystemUniforms{.progress = 0.5F, .duration_sec = 1.0F, .width = 640.0F, .height = 360.0F},
      custom_args, true);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan.value().passes[0].vector_source_width, 640.0F);
  EXPECT_EQ(plan.value().passes[0].vector_source_height, 360.0F);

  // Direct unguarded write p.series[1] = 0 must abort evaluation with render_failed!
  EffectPackage write_pkg = pkg;
  write_pkg.sha256 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
  write_pkg.script_source = R"lua(
    function eval(sys, p)
      p.series[1] = 0
      return svg.render('<svg viewBox="0 0 10 10"/>')
    end
  )lua";
  const auto write_res = evaluator.evaluate(write_pkg, SystemUniforms{}, custom_args, true);
  EXPECT_FALSE(write_res.has_value());
  EXPECT_EQ(write_res.error(), ErrorCode::render_failed);
  EXPECT_TRUE(evaluator.last_error_message().find("read-only") != std::string::npos);
}

TEST(lua_vector_dsl, HybridVectorToShaderMultiOutletExportsAndSandboxQuotas) {
  LuaEffectParamEvaluator evaluator;
  const SystemUniforms sys{.progress = 0.5F, .duration_sec = 2.0F, .width = 1280.0F, .height = 720.0F};

  // 1. Hybrid 2-pass filter with 2 output outlets:
  //    - Pass 1 (PassKind::vector_canvas -> "rt_mask" @ 0.5x): draws vector circle mask;
  //    - Pass 2 (PassKind::custom_shader -> "rt_tinted"): samples input_a + rt_mask;
  //    - exports = { final = "input_a", mask = "rt_mask", composite = "rt_tinted" }!
  InlineEffectSpec hybrid_spec;
  hybrid_spec.id = "com.yacut.filter.hybrid_multi_outlet";
  hybrid_spec.kind = EffectKind::filter;
  hybrid_spec.outputs = {"final", "mask", "composite"};
  InlineShaderSpec tint_shader;
  tint_shader.glsl_source = R"glsl(#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;
layout(std140, set = 0, binding = 0) uniform Params {
  float u_strength;
  vec3 _pad;
};
layout(set = 0, binding = 1) uniform sampler2D u_input_a;
layout(set = 0, binding = 2) uniform sampler2D u_mask;
void main() {
  vec4 base = texture(u_input_a, v_uv);
  float m = texture(u_mask, v_uv).a;
  frag_color = mix(base, vec4(1.0, 0.5, 0.2, 1.0), m * u_strength);
}
)glsl";
  tint_shader.textures = std::vector<yacut::effect::EffectTextureSlot>{
      yacut::effect::EffectTextureSlot{
          .binding = 1U,
          .name = "u_input_a",
          .source = yacut::effect::TextureSource::input_a,
      },
      yacut::effect::EffectTextureSlot{
          .binding = 2U,
          .name = "u_mask",
          .source = yacut::effect::TextureSource::prev_pass,
      },
  };
  hybrid_spec.shaders.emplace("tint_composite", std::move(tint_shader));
  hybrid_spec.script_source = R"lua(
    function eval(sys, p)
      local mask_scene = canvas.render(320, 180, function(c)
        c:with_clip({ 20, 20, 280, 140, rx = 16 }, function()
          c:with_layer({ opacity = 0.9, blur = 2.0 }, function()
            c:draw_circle(160, 90, 60, { fill = "#FFFFFFFF" })
          end)
        end)
      end)
      return {
        passes = {
          { canvas = mask_scene, scale = 0.5, output = "rt_mask" },
          {
            shader = "tint_composite",
            output = "rt_tinted",
            inputs = { u_input_a = "input_a", u_mask = "rt_mask" },
            uniforms = { u_strength = 0.85 }
          }
        },
        exports = {
          final = "input_a",
          mask = "rt_mask",
          composite = "rt_tinted"
        }
      }
    end
  )lua";

  const auto hybrid_pkg = yacut::effect::compile_inline_effect_package(hybrid_spec);
  ASSERT_TRUE(hybrid_pkg.has_value());

  const auto hybrid_plan = evaluator.evaluate(hybrid_pkg.value(), sys, {}, true);
  ASSERT_TRUE(hybrid_plan.has_value());
  ASSERT_EQ(hybrid_plan.value().passes.size(), std::size_t{2});
  EXPECT_EQ(hybrid_plan.value().passes[0].kind, PassKind::vector_canvas);
  EXPECT_EQ(hybrid_plan.value().passes[0].output, std::string("rt_mask"));
  EXPECT_NEAR(hybrid_plan.value().passes[0].scale, 0.5F, 1e-6F);
  EXPECT_TRUE(hybrid_plan.value().passes[0].textures.empty());

  EXPECT_EQ(hybrid_plan.value().passes[1].kind, PassKind::custom_shader);
  EXPECT_EQ(hybrid_plan.value().passes[1].shader_name, std::string("tint_composite"));
  EXPECT_EQ(hybrid_plan.value().passes[1].output, std::string("rt_tinted"));

  ASSERT_EQ(hybrid_plan.value().exports.size(), std::size_t{3});
  EXPECT_EQ(hybrid_plan.value().exports[0], (PortExport{"final", "input_a"}));
  EXPECT_EQ(hybrid_plan.value().exports[1], (PortExport{"mask", "rt_mask"}));
  EXPECT_EQ(hybrid_plan.value().exports[2], (PortExport{"composite", "rt_tinted"}));

  // 2. Zero-pass direct input_a passthrough when bypassed inside Lua script!
  EffectPackage passthrough_pkg = hybrid_pkg.value();
  passthrough_pkg.sha256 = "1111111122222222333333334444444455555555666666667777777788888888";
  passthrough_pkg.manifest.outputs = {"final", "mask"};
  passthrough_pkg.script_source = R"lua(
    function eval(sys, p)
      return {
        passes = {},
        exports = { final = "input_a", mask = "input_a" }
      }
    end
  )lua";
  const auto pt_plan = evaluator.evaluate(passthrough_pkg, sys, {}, true);
  ASSERT_TRUE(pt_plan.has_value());
  EXPECT_TRUE(pt_plan.value().passes.empty());
  ASSERT_EQ(pt_plan.value().exports.size(), std::size_t{2});

  // 3. Negative contract checks:
  // 3a) VectorPass declaring upstream GPU texture inputs -> invalid_argument
  EffectPackage bad_vec_in = hybrid_pkg.value();
  bad_vec_in.sha256 = "aaaa111122222222333333334444444455555555666666667777777788888888";
  bad_vec_in.manifest.outputs = {"final"};
  bad_vec_in.script_source = R"lua(
    function eval(sys, p)
      return {
        passes = {
          { svg = '<svg viewBox="0 0 16 16"><rect width="16" height="16"/></svg>',
            inputs = { u_tex = "input_a" }, output = "final" }
        }
      }
    end
  )lua";
  EXPECT_EQ(evaluator.evaluate(bad_vec_in, sys, {}, true).error(), ErrorCode::invalid_argument);

  // 3b) Generator exporting "input_a" -> invalid_argument
  EffectPackage bad_gen_exp = bad_vec_in;
  bad_gen_exp.sha256 = "bbbb111122222222333333334444444455555555666666667777777788888888";
  bad_gen_exp.manifest.kind = EffectKind::generator;
  bad_gen_exp.script_source = R"lua(
    function eval(sys, p)
      return { passes = {}, exports = { final = "input_a" } }
    end
  )lua";
  EXPECT_EQ(evaluator.evaluate(bad_gen_exp, sys, {}, true).error(), ErrorCode::invalid_argument);

  // 3c) Filter exporting "input_b" or unproduced "rt_missing" -> invalid_argument
  EffectPackage bad_flt_exp = bad_vec_in;
  bad_flt_exp.sha256 = "cccc111122222222333333334444444455555555666666667777777788888888";
  bad_flt_exp.manifest.kind = EffectKind::filter;
  bad_flt_exp.script_source = R"lua(
    function eval(sys, p)
      return { passes = {}, exports = { final = "input_b" } }
    end
  )lua";
  EXPECT_EQ(evaluator.evaluate(bad_flt_exp, sys, {}, true).error(), ErrorCode::invalid_argument);

  bad_flt_exp.sha256 = "dddd111122222222333333334444444455555555666666667777777788888888";
  bad_flt_exp.script_source = R"lua(
    function eval(sys, p)
      return {
        passes = { { svg = '<svg viewBox="0 0 16 16"/>', output = "rt_ok" } },
        exports = { final = "rt_missing" }
      }
    end
  )lua";
  EXPECT_EQ(evaluator.evaluate(bad_flt_exp, sys, {}, true).error(), ErrorCode::invalid_argument);

  // 3d) Escaped canvas context `c` called outside canvas.render callback -> safe runtime error!
  EffectPackage escaped_ctx = bad_vec_in;
  escaped_ctx.sha256 = "eeee111122222222333333334444444455555555666666667777777788888888";
  escaped_ctx.manifest.kind = EffectKind::generator;
  escaped_ctx.script_source = R"lua(
    function eval(sys, p)
      local leaked_c = nil
      local sc = canvas.render(32, 32, function(c) leaked_c = c end)
      leaked_c:draw_rect({ 0, 0, 10, 10 }, { fill = "#fff" })
      return sc
    end
  )lua";
  EXPECT_EQ(evaluator.evaluate(escaped_ctx, sys, {}, true).error(), ErrorCode::render_failed);
  EXPECT_TRUE(evaluator.last_error_message().find("outside") != std::string::npos);

  // 3e) pcall around failing c:with_transform callback keeps transform stack balanced!
  const EffectPackage balanced_pkg = compile_pure_lua_generator(
      R"lua(
        function eval(sys, p)
          return canvas.render(64, 64, function(c)
            local ok = pcall(function()
              c:with_transform({ x = 500, y = 500, scale = 10 }, function()
                error("intentional inner abort")
              end)
            end)
            assert(not ok)
            -- Must draw at un-shifted (8, 8), proving restore() balanced save()!
            c:draw_rect({ 8, 8, 16, 16 }, { fill = "#00FF00" })
          end)
        end
      )lua",
      {}, EffectViewBox{64U, 64U});
  const auto bal_plan = evaluator.evaluate(balanced_pkg, sys, {}, true);
  ASSERT_TRUE(bal_plan.has_value());
  std::vector<std::uint8_t> bal_rgba(std::size_t{64} * 64U * 4U, 0U);
  ASSERT_TRUE(VectorScene::rasterize_opaque_cpu(bal_plan.value().passes[0].vector_scene, 64.0F,
                                                64.0F, bal_rgba.data(), 64U, 64U, 0U,
                                                PixelFormat::rgba8));
  EXPECT_GT(bal_rgba[(16U * 64U + 16U) * 4U + 1U], 240U);

  // 4. Graded sandbox quota:
  //    - 25,000-instruction chart loop succeeds on generator (100,000 canvas budget),
  //      while failing under explicit tight LuaSandboxConfig{.max_instructions = 2000}!
  const EffectPackage heavy_chart = compile_pure_lua_generator(
      R"lua(
        function eval(sys, p)
          return canvas.render(200, 100, function(c)
            local acc = 0.0
            for i = 1, 4500 do
              acc = acc + math.sin(i * 0.01)
            end
            c:draw_rect({ 10, 10, 40 + (acc % 10), 40 }, { fill = "#38BDF8" })
          end)
        end
      )lua",
      {}, EffectViewBox{200U, 100U});
  EXPECT_TRUE(evaluator.evaluate(heavy_chart, sys, {}, true).has_value());

  LuaEffectParamEvaluator tight_eval(LuaSandboxConfig{.max_instructions = 1500U});
  EXPECT_EQ(tight_eval.evaluate(heavy_chart, sys, {}, true).error(), ErrorCode::timeout);
}
