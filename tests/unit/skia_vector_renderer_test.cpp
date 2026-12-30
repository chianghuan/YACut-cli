// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/cancel_view.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/pipeline/svg_image_decoder.hpp"
#include "yacut/text/font_registry.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/text/text_rasterizer.hpp"
#include "yacut/vector/colr_glyph.hpp"
#include "yacut/vector/lottie_animation.hpp"
#include "yacut/vector/svg_document.hpp"
#include "yacut/vector/svg_style_inliner.hpp"
#include "yacut/vector/vector_scene.hpp"

#if defined(__APPLE__)
#include "yacut/platform/apple/metal_renderer.hpp"
#endif

#if defined(YACUT_TEST_HAS_VULKAN_RENDERER)
#include "yacut/platform/vulkan/vulkan_renderer.hpp"
#endif

namespace {

#if defined(__APPLE__)
float f16_to_f32(std::uint16_t h) noexcept {
  const std::uint32_t hu = static_cast<std::uint32_t>(h);
  const std::uint32_t sign = (hu & 0x8000U) << 16U;
  const std::uint32_t exp = (hu >> 10U) & 0x1FU;
  const std::uint32_t mant = hu & 0x03FFU;
  std::uint32_t bits = 0;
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
#endif

struct ByteWriter {
  std::vector<std::uint8_t> data;

  void u8(std::uint8_t v) { data.push_back(v); }
  void u16(std::uint16_t v) {
    const std::uint32_t vu = static_cast<std::uint32_t>(v);
    data.push_back(static_cast<std::uint8_t>((vu >> 8U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>(vu & 0xFFU));
  }
  void i16(std::int16_t v) { u16(static_cast<std::uint16_t>(v)); }
  void u24(std::uint32_t v) {
    data.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  }
  void u32(std::uint32_t v) {
    data.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    data.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  }
  void tag(const char t[4]) {
    data.push_back(static_cast<std::uint8_t>(t[0]));
    data.push_back(static_cast<std::uint8_t>(t[1]));
    data.push_back(static_cast<std::uint8_t>(t[2]));
    data.push_back(static_cast<std::uint8_t>(t[3]));
  }
  void zeros(std::size_t count) { data.insert(data.end(), count, 0U); }
  void pad4() {
    while ((data.size() & 3U) != 0U) {
      data.push_back(0U);
    }
  }
};

std::vector<std::uint8_t> make_simple_rect_glyph(std::int16_t x0, std::int16_t y0,
                                                 std::int16_t x1, std::int16_t y1) {
  ByteWriter w;
  w.i16(1);  // numberOfContours = 1
  w.i16(x0);
  w.i16(y0);
  w.i16(x1);
  w.i16(y1);
  w.u16(3);  // endPtsOfContours[0] = 3 (4 vertices)
  w.u16(0);  // instructionLength = 0
  // 4 on-curve flags (0x01)
  for (int i = 0; i < 4; ++i) {
    w.u8(0x01);
  }
  // Clockwise contour in Y-up font space: (x0,y0) -> (x0,y1) -> (x1,y1) -> (x1,y0)
  // X deltas (16-bit signed): x0, 0, x1-x0, 0
  w.i16(x0);
  w.i16(0);
  w.i16(static_cast<std::int16_t>(x1 - x0));
  w.i16(0);
  // Y deltas (16-bit signed): y0, y1-y0, 0, y0-y1
  w.i16(y0);
  w.i16(static_cast<std::int16_t>(y1 - y0));
  w.i16(0);
  w.i16(static_cast<std::int16_t>(y0 - y1));
  w.pad4();
  return w.data;
}

std::uint32_t calc_sfnt_checksum(const std::vector<std::uint8_t>& tbl) noexcept {
  std::uint32_t sum = 0;
  for (std::size_t i = 0; i < tbl.size(); i += 4U) {
    std::uint32_t word = 0;
    for (std::size_t b = 0; b < 4U; ++b) {
      word = (word << 8U) | ((i + b < tbl.size()) ? tbl[i + b] : 0U);
    }
    sum += word;
  }
  return sum;
}

// 构造合法的内存 TrueType 彩色字体（含 gid1=[0..800]x[0..800], gid2=[200..600]x[200..600]；
// cmap 映射 'A'->1, 'B'->2；CPAL 调色板：[0]=Red, [1]=Blue, [2]=Green）。
std::vector<std::uint8_t> build_synthetic_color_ttf(const std::vector<std::uint8_t>& colr_table) {
  std::map<std::string, std::vector<std::uint8_t>> tables;

  // glyf + loca (3 glyphs: 0=.notdef, 1=outer 0..800, 2=inner 200..600)
  {
    const auto g0 = make_simple_rect_glyph(50, 50, 750, 750);
    const auto g1 = make_simple_rect_glyph(0, 0, 800, 800);
    const auto g2 = make_simple_rect_glyph(200, 200, 600, 600);
    ByteWriter glyf;
    ByteWriter loca;
    loca.u32(0);
    glyf.data.insert(glyf.data.end(), g0.begin(), g0.end());
    loca.u32(static_cast<std::uint32_t>(glyf.data.size()));
    glyf.data.insert(glyf.data.end(), g1.begin(), g1.end());
    loca.u32(static_cast<std::uint32_t>(glyf.data.size()));
    glyf.data.insert(glyf.data.end(), g2.begin(), g2.end());
    loca.u32(static_cast<std::uint32_t>(glyf.data.size()));
    tables["glyf"] = std::move(glyf.data);
    tables["loca"] = std::move(loca.data);
  }

  // head (54 bytes)
  {
    ByteWriter head;
    head.u32(0x00010000U);  // version 1.0
    head.u32(0x00010000U);  // fontRevision
    head.u32(0U);           // checkSumAdjustment
    head.u32(0x5F0F3CF5U);  // magicNumber
    head.u16(0x000BU);      // flags
    head.u16(1000U);        // unitsPerEm
    head.zeros(16);         // created + modified
    head.i16(0);            // xMin
    head.i16(0);            // yMin
    head.i16(800);          // xMax
    head.i16(800);          // yMax
    head.u16(0U);           // macStyle
    head.u16(8U);           // lowestRecPPEM
    head.i16(2);            // fontDirectionHint
    head.i16(1);            // indexToLocFormat = long (32-bit)
    head.i16(0);            // glyphDataFormat
    tables["head"] = std::move(head.data);
  }

  // hhea (36 bytes)
  {
    ByteWriter hhea;
    hhea.u32(0x00010000U);
    hhea.i16(800);   // ascender
    hhea.i16(-200);  // descender
    hhea.i16(0);     // lineGap
    hhea.u16(1000);  // advanceWidthMax
    hhea.i16(0);
    hhea.i16(0);
    hhea.i16(800);
    hhea.i16(1);
    hhea.i16(0);
    hhea.i16(0);
    hhea.zeros(8);
    hhea.i16(0);
    hhea.u16(3);  // numberOfHMetrics = 3
    tables["hhea"] = std::move(hhea.data);
  }

  // hmtx (3 * 4 bytes)
  {
    ByteWriter hmtx;
    for (int i = 0; i < 3; ++i) {
      hmtx.u16(900);
      hmtx.i16(0);
    }
    tables["hmtx"] = std::move(hmtx.data);
  }

  // maxp (32 bytes, version 1.0)
  {
    ByteWriter maxp;
    maxp.u32(0x00010000U);
    maxp.u16(3U);  // numGlyphs
    maxp.u16(8U);  // maxPoints
    maxp.u16(2U);  // maxContours
    maxp.zeros(22);
    tables["maxp"] = std::move(maxp.data);
  }

  // OS/2 (78 bytes, version 1)
  {
    ByteWriter os2;
    os2.u16(1U);
    os2.i16(500);
    os2.u16(400U);  // usWeightClass = Regular
    os2.u16(5U);    // usWidthClass
    os2.zeros(70);
    tables["OS/2"] = std::move(os2.data);
  }

  // name (format 0 minimal valid table)
  {
    ByteWriter name;
    name.u16(0U);
    name.u16(0U);
    name.u16(6U);
    tables["name"] = std::move(name.data);
  }

  // post (32 bytes, version 3.0)
  {
    ByteWriter post;
    post.u32(0x00030000U);
    post.zeros(28);
    tables["post"] = std::move(post.data);
  }

  // cmap (Unicode BMP format 4: 'A' (0x41)..'B' (0x42) -> gid = cp - 64 => 'A'->1, 'B'->2)
  {
    ByteWriter sub;
    sub.u16(4U);   // format 4
    sub.u16(32U);  // length
    sub.u16(0U);   // language
    sub.u16(4U);   // segCountX2 = 4 (2 segments)
    sub.u16(4U);   // searchRange
    sub.u16(1U);   // entrySelector
    sub.u16(0U);   // rangeShift
    // endCount: [0x0042, 0xFFFF]
    sub.u16(0x0042U);
    sub.u16(0xFFFFU);
    sub.u16(0U);  // reservedPad
    // startCount: [0x0041, 0xFFFF]
    sub.u16(0x0041U);
    sub.u16(0xFFFFU);
    // idDelta: [-64 (0xFFC0), 1] -> 0x41 - 64 = 1, 0x42 - 64 = 2
    sub.i16(-64);
    sub.i16(1);
    // idRangeOffset: [0, 0]
    sub.u16(0U);
    sub.u16(0U);

    ByteWriter cmap;
    cmap.u16(0U);   // version
    cmap.u16(1U);   // numTables
    cmap.u16(3U);   // platformID = Windows
    cmap.u16(1U);   // encodingID = Unicode BMP
    cmap.u32(12U);  // subtable offset
    cmap.data.insert(cmap.data.end(), sub.data.begin(), sub.data.end());
    tables["cmap"] = std::move(cmap.data);
  }

  // CPAL (version 0, 1 palette with 3 BGRA colors: [0]=Red, [1]=Blue, [2]=Green)
  {
    ByteWriter cpal;
    cpal.u16(0U);   // version
    cpal.u16(3U);   // numPaletteEntries
    cpal.u16(1U);   // numPalettes
    cpal.u16(3U);   // numColorRecords
    cpal.u32(14U);  // colorRecordsArrayOffset
    cpal.u16(0U);   // colorRecordIndices[0]
    // Entry 0: Red (BGRA = 0, 0, 255, 255)
    cpal.u8(0U);
    cpal.u8(0U);
    cpal.u8(255U);
    cpal.u8(255U);
    // Entry 1: Blue (BGRA = 255, 0, 0, 255)
    cpal.u8(255U);
    cpal.u8(0U);
    cpal.u8(0U);
    cpal.u8(255U);
    // Entry 2: Green (BGRA = 0, 255, 0, 255)
    cpal.u8(0U);
    cpal.u8(255U);
    cpal.u8(0U);
    cpal.u8(255U);
    tables["CPAL"] = std::move(cpal.data);
  }

  tables["COLR"] = colr_table;

  const auto num_tables = static_cast<std::uint16_t>(tables.size());
  std::uint16_t max_pow2 = 1U;
  std::uint16_t entry_sel = 0U;
  while (static_cast<std::uint16_t>(max_pow2 << 1U) <= num_tables) {
    max_pow2 = static_cast<std::uint16_t>(max_pow2 << 1U);
    ++entry_sel;
  }
  const auto search_range = static_cast<std::uint16_t>(max_pow2 * 16U);
  const auto range_shift = static_cast<std::uint16_t>(num_tables * 16U - search_range);

  ByteWriter sfnt;
  sfnt.u32(0x00010000U);
  sfnt.u16(num_tables);
  sfnt.u16(search_range);
  sfnt.u16(entry_sel);
  sfnt.u16(range_shift);

  std::uint32_t offset = 12U + static_cast<std::uint32_t>(num_tables) * 16U;
  for (const auto& [tag_str, tbl] : tables) {
    sfnt.tag(tag_str.c_str());
    sfnt.u32(calc_sfnt_checksum(tbl));
    sfnt.u32(offset);
    sfnt.u32(static_cast<std::uint32_t>(tbl.size()));
    offset += static_cast<std::uint32_t>((tbl.size() + 3U) & ~std::size_t{3U});
  }
  for (const auto& [_, tbl] : tables) {
    sfnt.data.insert(sfnt.data.end(), tbl.begin(), tbl.end());
    sfnt.pad4();
  }
  return sfnt.data;
}

std::vector<std::uint8_t> make_colrv0_table() {
  // gid 1 -> 2 layers: outer gid 1 (palette 0 = Red) + inner gid 2 (palette 2 = Green)
  ByteWriter colr;
  colr.u16(0U);   // version 0
  colr.u16(1U);   // numBaseGlyphRecords = 1
  colr.u32(14U);  // baseGlyphRecordsOffset
  colr.u32(20U);  // layerRecordsOffset
  colr.u16(2U);   // numLayerRecords = 2
  // BaseGlyphRecord[0]
  colr.u16(1U);  // glyphID = 1
  colr.u16(0U);  // firstLayerIndex = 0
  colr.u16(2U);  // numLayers = 2
  // LayerRecord[0]: gid 1, palette 0 (Red)
  colr.u16(1U);
  colr.u16(0U);
  // LayerRecord[1]: gid 2, palette 2 (Green)
  colr.u16(2U);
  colr.u16(2U);
  return colr.data;
}

std::vector<std::uint8_t> make_colrv1_table() {
  // COLR v1 header (34 bytes):
  // - gid 1 ('A'): PaintGlyph(gid=1) filled with horizontal PaintLinearGradient (Red -> Blue)
  // - gid 2 ('B'): PaintComposite(PLUS) combining backdrop Red->Blue gradient on gid 1 with
  //   translated PaintGlyph(gid=2) PaintSolid(Green)
  ByteWriter colr;
  colr.u16(1U);   // version 1
  colr.u16(0U);   // numBaseGlyphRecords
  colr.u32(0U);   // baseGlyphRecordsOffset
  colr.u32(0U);   // layerRecordsOffset
  colr.u16(0U);   // numLayerRecords
  colr.u32(34U);  // baseGlyphListOffset = 34
  colr.u32(0U);   // layerListOffset = 0
  colr.u32(0U);   // clipListOffset = 0
  colr.u32(0U);   // varIdxMapOffset = 0
  colr.u32(0U);   // itemVariationStoreOffset = 0

  // BaseGlyphList at offset 34 (4 + 2 * 6 = 16 bytes -> ends at offset 50):
  // Offsets inside BaseGlyphPaintRecord are relative to BaseGlyphList (34)!
  // Record 0: gid=1 -> paint at BaseGlyphList + 16 (file offset 50)
  // Record 1: gid=2 -> paint at BaseGlyphList + 53 (file offset 87)
  colr.u32(2U);   // numBaseGlyphPaintRecords = 2
  colr.u16(1U);   // glyphID = 1
  colr.u32(16U);  // paintOffset -> file offset 50
  colr.u16(2U);   // glyphID = 2
  colr.u32(53U);  // paintOffset -> file offset 87

  // File offset 50: PaintGlyph (6 bytes) -> child PaintLinearGradient at +6 (file offset 56)
  colr.u8(10U);   // FT_COLR_PAINTFORMAT_GLYPH = 10
  colr.u24(6U);   // paintOffset = 6
  colr.u16(1U);   // glyphID = 1

  // File offset 56: PaintLinearGradient (16 bytes) -> ColorLine at +16 (file offset 72)
  colr.u8(4U);    // FT_COLR_PAINTFORMAT_LINEAR_GRADIENT = 4
  colr.u24(16U);  // colorLineOffset = 16
  colr.i16(0);    // x0 = 0
  colr.i16(0);    // y0 = 0
  colr.i16(800);  // x1 = 800
  colr.i16(0);    // y1 = 0
  colr.i16(0);    // x2 = 0
  colr.i16(100);  // y2 = 100 (perpendicular to +X gradient axis)

  // File offset 72: ColorLine (3 + 2*6 = 15 bytes -> ends at file offset 87)
  colr.u8(0U);       // extend = PAD
  colr.u16(2U);      // numStops = 2
  colr.i16(0);       // stop 0 offset = 0.0 (F2Dot14)
  colr.u16(0U);      // paletteIndex = 0 (Red)
  colr.i16(0x4000);  // alpha = 1.0 (F2Dot14)
  colr.i16(0x4000);  // stop 1 offset = 1.0 (F2Dot14)
  colr.u16(1U);      // paletteIndex = 1 (Blue)
  colr.i16(0x4000);  // alpha = 1.0

  // File offset 87: PaintComposite (8 bytes) for gid 2:
  // - sourcePaintOffset = +8 (file offset 95: PaintTranslate -> PaintGlyph(gid=2) -> PaintSolid(Green))
  // - compositeMode = FT_COLR_COMPOSITE_PLUS (12)
  // - backdropPaintOffset: PaintColrGlyph referencing gid=1 at +27 (file offset 114)
  colr.u8(32U);   // FT_COLR_PAINTFORMAT_COMPOSITE = 32
  colr.u24(8U);   // sourcePaintOffset -> 95
  colr.u8(12U);   // compositeMode = PLUS (12)
  colr.u24(27U);  // backdropPaintOffset -> 114

  // File offset 95: PaintTranslate (8 bytes) -> child PaintGlyph at +8 (file offset 103)
  colr.u8(14U);   // PaintTranslate (format 14: format(1) + paintOffset(3) + dx(2) + dy(2) = 8B)
  colr.u24(8U);   // paintOffset -> 103
  colr.i16(40);   // dx = +40 FUnits
  colr.i16(0);    // dy = 0

  // File offset 103: PaintGlyph (6 bytes) -> PaintSolid at +6 (file offset 109)
  colr.u8(10U);
  colr.u24(6U);
  colr.u16(2U);   // inner square gid = 2

  // File offset 109: PaintSolid (5 bytes -> ends at 114)
  colr.u8(2U);       // FT_COLR_PAINTFORMAT_SOLID = 2
  colr.u16(2U);      // paletteIndex = 2 (Green)
  colr.i16(0x4000);  // alpha = 1.0

  // File offset 114: PaintColrGlyph (3 bytes -> reuses gid 1 gradient DAG!)
  colr.u8(11U);  // FT_COLR_PAINTFORMAT_COLR_GLYPH = 11
  colr.u16(1U);  // glyphID = 1

  return colr.data;
}

constexpr std::string_view kComplexStyledSvg = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 180 60">
  <defs>
    <style type="text/css"><![CDATA[
      /* Illustrator / Figma exported CSS stylesheet */
      rect { fill: #0000FF; }
      .card, .badge { fill: #FF0000; stroke-width: 0; }
      g.panel > .accent { fill: #0000FF; fill-opacity: 1.0; }
      #hero { fill: #FF00FF; }
    ]]></style>
  </defs>
  <rect class="card" x="0" y="0" width="45" height="60"/>
  <g class="panel">
    <rect class="card accent" x="45" y="0" width="45" height="60"/>
  </g>
  <rect id="hero" class="card" x="90" y="0" width="45" height="60"/>
  <rect id="inline_wins" class="card" x="135" y="0" width="45" height="60" style="fill: #00FF00"/>
</svg>)svg";

constexpr std::string_view kDeterministicLottieJson = R"json({
  "v": "5.7.4",
  "fr": 30,
  "ip": 0,
  "op": 30,
  "w": 120,
  "h": 60,
  "nm": "SeekDeterminism",
  "ddd": 0,
  "assets": [],
  "layers": [
    {
      "ddd": 0,
      "ind": 1,
      "ty": 4,
      "nm": "Runner",
      "sr": 1,
      "ks": {
        "o": {"a": 0, "k": 100},
        "r": {"a": 0, "k": 0},
        "p": {
          "a": 1,
          "k": [
            {"t": 0, "s": [20, 30, 0], "e": [100, 30, 0]},
            {"t": 30, "s": [100, 30, 0]}
          ]
        },
        "a": {"a": 0, "k": [0, 0, 0]},
        "s": {"a": 0, "k": [100, 100, 100]}
      },
      "ao": 0,
      "shapes": [
        {
          "ty": "rc",
          "d": 1,
          "s": {"a": 0, "k": [28, 28]},
          "p": {"a": 0, "k": [0, 0]},
          "r": {"a": 0, "k": 4},
          "nm": "Box"
        },
        {
          "ty": "fl",
          "c": {"a": 0, "k": [0.1, 0.8, 0.2, 1]},
          "o": {"a": 0, "k": 100},
          "r": 1,
          "nm": "Fill"
        }
      ],
      "ip": 0,
      "op": 30,
      "st": 0
    }
  ]
})json";

}  // namespace

TEST(SkiaVectorBackend, SvgStyleInlinerSpecificityAndInlinePrecedence) {
  const std::string inlined = yacut::vector::inline_svg_styles(kComplexStyledSvg);
  EXPECT_EQ(inlined.find("<style"), std::string::npos);

  auto doc_res = yacut::vector::SvgDocument::parse(kComplexStyledSvg);
  ASSERT_TRUE(doc_res.has_value());
  EXPECT_EQ(static_cast<int>(std::lround(doc_res.value().intrinsic_width())), 180);
  EXPECT_EQ(static_cast<int>(std::lround(doc_res.value().intrinsic_height())), 60);

  std::vector<std::uint8_t> bgra(std::size_t{180} * 60U * 4U, 0U);
  ASSERT_TRUE(doc_res.value().rasterize_bgra8_straight(bgra.data(), 180U, 60U, std::size_t{180} * 4U));

  auto px = [&](std::uint32_t x, std::uint32_t y) {
    return &bgra[(static_cast<std::size_t>(y) * 180U + x) * 4U];
  };

  // Zone 0 (x=22): .card overrides rect -> Red (BGRA = 0, 0, 255, 255)
  EXPECT_EQ(px(22, 30)[0], 0U);
  EXPECT_EQ(px(22, 30)[1], 0U);
  EXPECT_EQ(px(22, 30)[2], 255U);
  EXPECT_EQ(px(22, 30)[3], 255U);

  // Zone 1 (x=67): g.panel > .accent (specificity 0,2,1) overrides .card (0,1,0) -> Blue
  EXPECT_EQ(px(67, 30)[0], 255U);
  EXPECT_EQ(px(67, 30)[1], 0U);
  EXPECT_EQ(px(67, 30)[2], 0U);
  EXPECT_EQ(px(67, 30)[3], 255U);

  // Zone 2 (x=112): #hero (specificity 1,0,0) overrides .card -> Magenta (255, 0, 255, 255)
  EXPECT_EQ(px(112, 30)[0], 255U);
  EXPECT_EQ(px(112, 30)[1], 0U);
  EXPECT_EQ(px(112, 30)[2], 255U);
  EXPECT_EQ(px(112, 30)[3], 255U);

  // Zone 3 (x=157): inline style="fill: #00FF00" MUST NOT be clobbered -> Green (0, 255, 0, 255)
  EXPECT_EQ(px(157, 30)[0], 0U);
  EXPECT_EQ(px(157, 30)[1], 255U);
  EXPECT_EQ(px(157, 30)[2], 0U);
  EXPECT_EQ(px(157, 30)[3], 255U);
}

TEST(SkiaVectorBackend, SkottieMultiFrameRandomSeekDeterminism) {
  auto anim_res = yacut::vector::LottieAnimation::parse(kDeterministicLottieJson);
  ASSERT_TRUE(anim_res.has_value());
  auto& anim = anim_res.value();
  EXPECT_EQ(static_cast<int>(anim.width()), 120);
  EXPECT_EQ(static_cast<int>(anim.height()), 60);
  EXPECT_EQ(static_cast<int>(std::lround(anim.total_frames())), 30);

  const std::size_t frame_bytes = std::size_t{120} * 60U * 4U;
  std::vector<std::uint8_t> f0_first(frame_bytes), f15_first(frame_bytes), f27_first(frame_bytes);
  std::vector<std::uint8_t> f0_after(frame_bytes), f15_after(frame_bytes), f27_after(frame_bytes);

  ASSERT_TRUE(anim.render_frame_bgra8_straight(0.0, f0_first.data(), 120U, 60U, 480U));
  ASSERT_TRUE(anim.render_frame_bgra8_straight(15.0, f15_first.data(), 120U, 60U, 480U));
  ASSERT_TRUE(anim.render_frame_bgra8_straight(27.0, f27_first.data(), 120U, 60U, 480U));

  // Non-monotonic backward/forward random seeks must produce identical bytes to initial pass.
  ASSERT_TRUE(anim.render_frame_bgra8_straight(15.0, f15_after.data(), 120U, 60U, 480U));
  ASSERT_TRUE(anim.render_frame_bgra8_straight(0.0, f0_after.data(), 120U, 60U, 480U));
  ASSERT_TRUE(anim.render_frame_bgra8_straight(27.0, f27_after.data(), 120U, 60U, 480U));

  EXPECT_EQ(f0_first, f0_after);
  EXPECT_EQ(f15_first, f15_after);
  EXPECT_EQ(f27_first, f27_after);
  EXPECT_TRUE(f0_first != f15_first);
  EXPECT_TRUE(f15_first != f27_first);

  // Also verify SkPicture scene recording from Lottie frame.
  yacut::vector::VectorScene scene15 = anim.record_frame_scene(15.0);
  ASSERT_TRUE(scene15.valid());
  std::vector<std::uint8_t> scene_buf(frame_bytes, 0U);
  ASSERT_TRUE(scene15.rasterize_cpu(scene_buf.data(), 120U, 60U, 480U,
                                    yacut::core::PixelFormat::bgra8,
                                    yacut::hal::AlphaMode::straight));
  // Center pixel at frame 15 (x=60, y=30) must be green.
  const std::uint8_t* center = &scene_buf[(std::size_t{30} * 120U + 60U) * 4U];
  EXPECT_TRUE(center[1] > 180U);
  EXPECT_EQ(center[3], 255U);
}

TEST(SkiaVectorBackend, ColrV0AndColrV1GradientCompositeGlyphsEndToEnd) {
  // 1. COLRv0 layered glyph: outer Red square + inner Green square
  const std::vector<std::uint8_t> colr_v0_ttf = build_synthetic_color_ttf(make_colrv0_table());
  {
    yacut::vector::ColrGlyphRequest req{};
    req.face_cache_id = 1001ULL;
    req.font_bytes = colr_v0_ttf;
    req.glyph_id = 1U;
    req.px_size = 64U;
    auto bmp = yacut::vector::rasterize_colr_glyph(req);
    ASSERT_TRUE(bmp.has_value());
    EXPECT_TRUE(bmp->width >= 48 && bmp->height >= 48);

    bool saw_red_border = false;
    bool saw_green_center = false;
    for (int y = 0; y < bmp->height; ++y) {
      for (int x = 0; x < bmp->width; ++x) {
        const std::uint8_t* p = &bmp->premul_rgba8[(static_cast<std::size_t>(y) *
                                                    static_cast<std::size_t>(bmp->width) +
                                                    static_cast<std::size_t>(x)) *
                                                   4U];
        if (p[3] > 240U && p[0] > 220U && p[1] < 30U && p[2] < 30U) {
          saw_red_border = true;
        }
        if (p[3] > 240U && p[1] > 220U && p[0] < 30U && p[2] < 30U) {
          saw_green_center = true;
        }
      }
    }
    EXPECT_TRUE(saw_red_border);
    EXPECT_TRUE(saw_green_center);
  }

  // 2. COLRv1 linear gradient + composite PLUS blend + TextEngine integration
  const std::vector<std::uint8_t> colr_v1_ttf = build_synthetic_color_ttf(make_colrv1_table());
  {
    yacut::vector::ColrGlyphRequest req{};
    req.face_cache_id = 1002ULL;
    req.font_bytes = colr_v1_ttf;
    req.glyph_id = 1U;  // Linear gradient Red -> Blue
    req.px_size = 80U;
    auto grad_bmp = yacut::vector::rasterize_colr_glyph(req);
    ASSERT_TRUE(grad_bmp.has_value());
    ASSERT_TRUE(grad_bmp->width >= 50 && grad_bmp->height >= 50);

    const auto mid_y = static_cast<std::size_t>(grad_bmp->height / 2);
    const auto bmp_w = static_cast<std::size_t>(grad_bmp->width);
    const std::uint8_t* left_px = &grad_bmp->premul_rgba8[(mid_y * bmp_w + 8U) * 4U];
    const std::uint8_t* mid_px = &grad_bmp->premul_rgba8[(mid_y * bmp_w + bmp_w / 2U) * 4U];
    const std::uint8_t* right_px = &grad_bmp->premul_rgba8[(mid_y * bmp_w + bmp_w - 9U) * 4U];

    // Left is predominantly Red, middle is interpolated Purple, right is predominantly Blue.
    EXPECT_TRUE(left_px[0] > 180U && left_px[2] < 80U);
    EXPECT_TRUE(mid_px[0] > 80U && mid_px[2] > 80U);
    EXPECT_TRUE(right_px[2] > 180U && right_px[0] < 80U);

    // End-to-end TextEngine layout + rasterize_text on 'AB' (exercises glyph_raster_cache.cpp)
    yacut::text::FontRegistry reg(yacut::text::FontDiscoveryMode::bundled_only);
    yacut::text::FontBuffer font_buf(colr_v1_ttf.begin(), colr_v1_ttf.end());
    ASSERT_TRUE(reg.register_font_bytes("colrv1_synth", std::move(font_buf)).ok());
    const auto snap = reg.clone_snapshot();

    yacut::text::TextLayoutStyle style{};
    style.font_asset_id = "colrv1_synth";
    style.font_size = 64.0F;
    const auto lay = yacut::text::layout_text("AB", style, {}, snap);
    ASSERT_EQ(lay.glyphs.size(), 2U);
    EXPECT_TRUE(lay.glyphs[0].face.metadata().has_color_table);

    yacut::text::GlyphBitmapCache gcache(4ULL * 1024ULL * 1024ULL);
    yacut::text::TextRasterOptions ropts{};
    ropts.pixel_format = yacut::text::TextPixelFormat::straight_rgba8;
    const auto text_img = yacut::text::rasterize_text(lay, style, ropts, nullptr, &gcache);
    ASSERT_TRUE(text_img.width > 0 && text_img.height > 0);

    bool saw_composite_plus_green = false;
    for (std::size_t i = 0; i + 3 < text_img.pixels.size(); i += 4U) {
      // Glyph 'B' adds Green (PLUS composite) over the Red/Blue gradient -> R+G+B with G >= 240.
      if (text_img.pixels[i + 3] > 240U && text_img.pixels[i + 1] > 220U &&
          (text_img.pixels[i + 0] > 60U || text_img.pixels[i + 2] > 60U)) {
        saw_composite_plus_green = true;
        break;
      }
    }
    EXPECT_TRUE(saw_composite_plus_green);
  }
  yacut::vector::clear_colr_typeface_cache();
}

#if defined(__APPLE__)
TEST(SkiaVectorBackend, MetalGpuZeroCopyRgba16fHdrUnclippedAndCompositorInterop) {
  yacut::platform::apple::MetalRenderer renderer;
  if (!renderer.valid()) {
    return;
  }
  yacut::hal::IVectorRenderer* vec_renderer = renderer.vector_renderer();
  ASSERT_TRUE(vec_renderer != nullptr);

  // Build vector scene with super-white HDR linear color SkColor4f{2.5f, 1.2f, 0.5f, 1.0f}.
  yacut::vector::VectorSceneBuilder builder(64.0F, 64.0F);
  yacut::vector::VectorPaint hdr_paint{};
  hdr_paint.stroke = false;
  hdr_paint.color = yacut::vector::VectorColor4f{2.5F, 1.2F, 0.5F, 1.0F};
  hdr_paint.color_is_linear = true;
  builder.draw_rect(yacut::vector::VectorRect{8.0F, 8.0F, 48.0F, 48.0F}, hdr_paint);
  yacut::vector::VectorScene hdr_scene = builder.finish();
  ASSERT_TRUE(hdr_scene.valid());

  const yacut::hal::ColorInfo linear_color{
      yacut::hal::ColorPrimaries::bt709,
      yacut::hal::TransferFunction::linear,
      yacut::hal::MatrixCoefficients::identity,
      yacut::hal::ColorRange::full,
      yacut::hal::BitDepth::float16,
      yacut::hal::AlphaMode::premultiplied,
  };

  // 1. Direct GPU render into RGBA16F cpu_buffer (WrapBackendTexture on MTLStorageModeShared F16)
  //    and verify raw IEEE-754 half-float pixels preserve > 1.0 HDR values without clamping!
  {
    yacut::hal::VectorRenderRequest req{};
    req.scene = hdr_scene.opaque_payload();
    req.source_width = 64.0F;
    req.source_height = 64.0F;
    req.output = yacut::hal::TextureDescriptor{
        yacut::hal::TextureKind::cpu_buffer, yacut::hal::PixelFormat::rgba16f, 64U, 64U};
    req.output_color = linear_color;
    req.clear_transparent = true;

    auto res = yacut::core::sync_wait(vec_renderer->render(req, yacut::core::VideoToken{}));
    ASSERT_TRUE(res.has_value());
    ASSERT_TRUE(res.value().frame.valid());
    const auto* gpu_tex = res.value().frame.as<yacut::hal::GpuTexture>();
    ASSERT_TRUE(gpu_tex != nullptr && gpu_tex->native_texture != nullptr);

    const auto* half_px = static_cast<const std::uint16_t*>(gpu_tex->native_texture);
    // Center pixel (32, 32): HDR super-white {2.5, 1.2, 0.5, 1.0}
    const std::uint16_t* c = &half_px[(std::size_t{32} * 64U + 32U) * 4U];
    const float r = f16_to_f32(c[0]);
    const float g = f16_to_f32(c[1]);
    const float b = f16_to_f32(c[2]);
    const float a = f16_to_f32(c[3]);
    EXPECT_TRUE(r > 2.45F && r < 2.55F);
    EXPECT_TRUE(g > 1.15F && g < 1.25F);
    EXPECT_TRUE(b > 0.48F && b < 0.52F);
    EXPECT_TRUE(a > 0.99F && a < 1.01F);

    // Corner pixel (2, 2): transparent clear (0, 0, 0, 0)
    const std::uint16_t* corner = &half_px[(std::size_t{2} * 64U + 2U) * 4U];
    EXPECT_EQ(corner[3], 0U);
  }

  // 2. Zero-copy native_texture RGBA16F render -> CompositorOp RGBA16F composition -> HDR verify!
  {
    yacut::hal::VectorRenderRequest vec_req{};
    vec_req.scene = hdr_scene.opaque_payload();
    vec_req.output = yacut::hal::TextureDescriptor{
        yacut::hal::TextureKind::native_texture, yacut::hal::PixelFormat::rgba16f, 64U, 64U};
    vec_req.output_color = linear_color;
    vec_req.clear_transparent = true;

    auto vec_res =
        yacut::core::sync_wait(vec_renderer->render(vec_req, yacut::core::VideoToken{}));
    ASSERT_TRUE(vec_res.has_value());
    ASSERT_TRUE(vec_res.value().frame.valid());

    // Feed native_texture directly into MetalRenderer compositor at 0.25 opacity:
    // - Unclipped HDR {2.5, 1.2, 0.5} * 0.25 -> linear {0.625, 0.30, 0.125} (peak <= 1.0, below BT.2390 knee)
    //   -> sRGB8 {R ~ 207, G ~ 149, B ~ 99}.
    // - Had Skia or WrapBackendTexture clipped {2.5, 1.2, 0.5} to {1.0, 1.0, 0.5} in native_texture,
    //   0.25 opacity would have yielded linear {0.25, 0.25, 0.125} -> sRGB8 {R == G ~ 137}!
    yacut::hal::RenderLayer layer{};
    layer.texture = vec_res.value().frame;
    layer.opacity = 0.25F;
    layer.blend = yacut::hal::BlendMode::source_over;
    const std::array<yacut::hal::RenderLayer, 1> layers{layer};

    yacut::hal::RenderRequest comp_req{};
    comp_req.layers = layers;
    comp_req.output = yacut::hal::TextureDescriptor{
        yacut::hal::TextureKind::native_texture, yacut::hal::PixelFormat::rgba16f, 64U, 64U};
    comp_req.output_color = linear_color;
    comp_req.clear_transparent = false;

    auto comp_res = yacut::core::sync_wait(
        renderer.compositor_renderer()->render(comp_req, yacut::core::VideoToken{}));
    ASSERT_TRUE(comp_res.has_value());
    ASSERT_TRUE(comp_res.value().frame.valid());

    std::vector<std::uint8_t> sdr_bgra(std::size_t{64} * 64U * 4U, 0U);
    yacut::hal::ReadbackTarget rb{};
    rb.data = sdr_bgra.data();
    rb.width = 64U;
    rb.height = 64U;
    rb.stride = std::size_t{64} * 4U;
    rb.format = yacut::hal::PixelFormat::bgra8;
    rb.output_color = yacut::hal::ColorInfo{
        yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::srgb,
        yacut::hal::MatrixCoefficients::identity, yacut::hal::ColorRange::full,
        yacut::hal::BitDepth::bit8, yacut::hal::AlphaMode::premultiplied};
    ASSERT_TRUE(renderer.context().readback(comp_res.value().frame, rb).ok());

    const std::uint8_t* mid = &sdr_bgra[(std::size_t{32} * 64U + 32U) * 4U];
    const int b_u8 = static_cast<int>(mid[0]);
    const int g_u8 = static_cast<int>(mid[1]);
    const int r_u8 = static_cast<int>(mid[2]);
    const int a_u8 = static_cast<int>(mid[3]);
    EXPECT_NEAR(r_u8, 207, 4);
    EXPECT_NEAR(g_u8, 149, 4);
    EXPECT_NEAR(b_u8, 99, 4);
    EXPECT_EQ(a_u8, 255);
  }

  // 3. trim_caches() + reset_pools() + subsequent render + cancellation & validation checks
  renderer.trim_caches();
  renderer.reset_pools();

  auto svg_doc = yacut::vector::SvgDocument::parse(kComplexStyledSvg);
  ASSERT_TRUE(svg_doc.has_value());
  const auto svg_scene = yacut::vector::VectorScene::from_svg(svg_doc.value());
  ASSERT_TRUE(svg_scene.valid());

  yacut::hal::VectorRenderRequest bgra_req{};
  bgra_req.scene = svg_scene.opaque_payload();
  bgra_req.output = yacut::hal::TextureDescriptor{
      yacut::hal::TextureKind::cpu_buffer, yacut::hal::PixelFormat::bgra8, 180U, 60U};
  bgra_req.output_color = yacut::hal::ColorInfo{
      yacut::hal::ColorPrimaries::bt709, yacut::hal::TransferFunction::srgb,
      yacut::hal::MatrixCoefficients::identity, yacut::hal::ColorRange::full,
      yacut::hal::BitDepth::bit8, yacut::hal::AlphaMode::premultiplied};
  auto after_reset =
      yacut::core::sync_wait(vec_renderer->render(bgra_req, yacut::core::VideoToken{}));
  ASSERT_TRUE(after_reset.has_value());
  const auto* bgra_px = static_cast<const std::uint8_t*>(
      after_reset.value().frame.as<yacut::hal::GpuTexture>()->native_texture);
  // Zone 3 (x=157, y=30): inline style Green -> BGRA = (0, 255, 0, 255)
  EXPECT_EQ(bgra_px[(30U * 180U + 157U) * 4U + 1], 255U);

  // Null scene -> invalid_argument
  yacut::hal::VectorRenderRequest null_req = bgra_req;
  null_req.scene.reset();
  auto null_res =
      yacut::core::sync_wait(vec_renderer->render(null_req, yacut::core::VideoToken{}));
  EXPECT_FALSE(null_res.has_value());
  EXPECT_EQ(null_res.error(), yacut::core::ErrorCode::invalid_argument);

  // Cancelled token -> cancelled
  std::atomic<std::uint64_t> cur_epoch{1};
  std::atomic<std::uint64_t> floor_epoch{1};
  yacut::core::VideoToken cancelled_tok{};
  cancelled_tok.context.epoch = 0;
  cancelled_tok.context.cancel = yacut::core::CancelView(&cur_epoch, &floor_epoch);
  auto cancel_res = yacut::core::sync_wait(vec_renderer->render(bgra_req, cancelled_tok));
  EXPECT_FALSE(cancel_res.has_value());
  EXPECT_EQ(cancel_res.error(), yacut::core::ErrorCode::cancelled);
}
#endif
