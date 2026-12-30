// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/vector_text.hpp"

#include <algorithm>
#include <cmath>

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkFont.h"
#include "include/core/SkFontTypes.h"
#include "include/core/SkImage.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkPoint.h"
#include "include/core/SkSamplingOptions.h"
#include "include/core/SkTextBlob.h"
#include "include/core/SkTypeface.h"

#include "yacut/core/color_math.hpp"
#include "yacut/vector/skia_interop_internal.hpp"
#include "yacut/vector/vector_scene.hpp"

namespace yacut::vector::internal {
namespace {

std::uint8_t color_channel_to_srgb_u8(float c, bool is_linear) noexcept {
  const float srgb = is_linear ? core::color_math::linear_to_srgb(c) : std::clamp(c, 0.0F, 1.0F);
  return static_cast<std::uint8_t>(std::clamp(std::lround(srgb * 255.0F), 0L, 255L));
}

}  // namespace

void draw_vector_glyph_run_to_canvas(const VectorGlyphRun& run, SkCanvas* canvas,
                                     const SkPaint& sk_paint, const VectorPaint& vp) {
  if (canvas == nullptr || run.glyphs.empty() || run.font_bytes.empty() ||
      !std::isfinite(run.font_size) || run.font_size <= 0.0F) {
    return;
  }

  // 1) 彩色字形（COLRv0/v1 / sbix）分流路径：逐字形光栅化并绘制（描边 Pass 跳过位图彩色 Emoji）。
  if (run.has_color_table) {
    if (vp.stroke) {
      return;
    }
    const auto px_size =
        static_cast<std::uint16_t>(std::clamp(std::lround(run.font_size), 1L, 1024L));
    const std::uint8_t fg_r = color_channel_to_srgb_u8(vp.color.r, vp.color_is_linear);
    const std::uint8_t fg_g = color_channel_to_srgb_u8(vp.color.g, vp.color_is_linear);
    const std::uint8_t fg_b = color_channel_to_srgb_u8(vp.color.b, vp.color_is_linear);
    const auto fg_a = static_cast<std::uint8_t>(
        std::clamp(std::lround(std::clamp(vp.color.a, 0.0F, 1.0F) * 255.0F), 0L, 255L));

    SkPaint img_paint;
    img_paint.setAntiAlias(vp.anti_alias);
    img_paint.setAlphaf(std::clamp(vp.color.a, 0.0F, 1.0F));
    img_paint.setBlendMode(sk_paint.getBlendMode_or(SkBlendMode::kSrcOver));
    img_paint.setImageFilter(sk_paint.refImageFilter());

    for (const VectorGlyphPos& gp : run.glyphs) {
      ColrGlyphRequest req;
      req.face_cache_id = run.face_cache_id;
      req.font_bytes = run.font_bytes;
      req.face_index = run.face_index;
      req.glyph_id = gp.glyph_id;
      req.px_size = px_size;
      req.fg_r = fg_r;
      req.fg_g = fg_g;
      req.fg_b = fg_b;
      req.fg_a = fg_a;
      req.var_axes = run.var_axes;

      const auto bmp = rasterize_colr_glyph(req);
      if (!bmp.has_value() || bmp->width <= 0 || bmp->height <= 0 || bmp->premul_rgba8.empty()) {
        continue;
      }
      const SkImageInfo info = SkImageInfo::Make(bmp->width, bmp->height, kRGBA_8888_SkColorType,
                                                 kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
      const SkPixmap pixmap(info, bmp->premul_rgba8.data(),
                            static_cast<std::size_t>(bmp->width) * 4U);
      sk_sp<SkImage> img = SkImages::RasterFromPixmapCopy(pixmap);
      if (img) {
        canvas->drawImage(img.get(), gp.x + static_cast<float>(bmp->bearing_x),
                          gp.y - static_cast<float>(bmp->bearing_y),
                          SkSamplingOptions(SkFilterMode::kLinear), &img_paint);
      }
    }
    return;
  }

  // 2) 单色可缩放矢量字体快路径：共享 SkTypeface 缓存 + SkFont 线性无 Hinting 度量 + SkTextBlob。
  sk_sp<SkTypeface> tf(get_or_ref_cached_sk_typeface(run.face_cache_id, run.font_bytes,
                                                     run.face_index, run.var_axes));
  if (!tf) {
    return;
  }

  SkFont font(std::move(tf), run.font_size);
  font.setEdging(vp.anti_alias ? SkFont::Edging::kAntiAlias : SkFont::Edging::kAlias);
  font.setSubpixel(true);
  font.setLinearMetrics(true);
  font.setHinting(SkFontHinting::kNone);
  font.setEmbolden(run.synthetic_bold);
  font.setSkewX(run.synthetic_italic ? -0.25F : 0.0F);

  SkTextBlobBuilder builder;
  const int count = static_cast<int>(run.glyphs.size());
  const SkTextBlobBuilder::RunBuffer& buf = builder.allocRunPos(font, count);
  SkPoint* pts = buf.points();
  for (int i = 0; i < count; ++i) {
    buf.glyphs[i] = run.glyphs[static_cast<std::size_t>(i)].glyph_id;
    pts[i] = SkPoint::Make(run.glyphs[static_cast<std::size_t>(i)].x,
                           run.glyphs[static_cast<std::size_t>(i)].y);
  }

  sk_sp<SkTextBlob> blob = builder.make();
  if (blob) {
    canvas->drawTextBlob(blob.get(), 0.0F, 0.0F, sk_paint);
  }
}

}  // namespace yacut::vector::internal
