// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/vector/colr_glyph.hpp"
#include "yacut/vector/skia_interop_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ft2build.h>
#include FT_BBOX_H
#include FT_COLOR_H
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H

#include "include/core/SkBlendMode.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkFont.h"
#include "include/core/SkFontArguments.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPoint.h"
#include "include/core/SkRect.h"
#include "include/core/SkShader.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTileMode.h"
#include "include/core/SkTypeface.h"
#include "include/effects/SkGradientShader.h"

#if defined(__APPLE__)
#include "include/ports/SkFontMgr_mac_ct.h"
#elif defined(_WIN32)
#include "include/ports/SkTypeface_win.h"
#else
#include "include/ports/SkFontMgr_empty.h"
#endif

namespace yacut::vector {
namespace {

constexpr std::size_t kMaxCachedTypefaces = 64U;
constexpr std::size_t kThreadLocalFtCacheCap = 24U;
constexpr int kMaxColrRecursionDepth = 64;
constexpr float kPiF = 3.14159265358979323846F;

sk_sp<SkFontMgr> colr_font_mgr() {
#if defined(__APPLE__)
  static const sk_sp<SkFontMgr> kMgr = SkFontMgr_New_CoreText(nullptr);
  return kMgr;
#elif defined(_WIN32)
  static const sk_sp<SkFontMgr> kMgr = SkFontMgr_New_DirectWrite();
  return kMgr;
#else
  static const sk_sp<SkFontMgr> kMgr = SkFontMgr_New_Custom_Empty();
  return kMgr;
#endif
}

struct TypefaceCacheKey {
  std::uint64_t face_cache_id = 0;
  std::uint32_t face_index = 0;
  std::uint64_t axes_hash = 0;

  bool operator==(const TypefaceCacheKey&) const noexcept = default;
};

struct TypefaceCacheKeyHash {
  std::size_t operator()(const TypefaceCacheKey& k) const noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) { h = (h ^ v) * 1099511628211ULL; };
    mix(k.face_cache_id);
    mix(k.face_index);
    mix(k.axes_hash);
    return static_cast<std::size_t>(h);
  }
};

std::uint64_t hash_var_axes(std::span<const ColrVarAxis> axes) noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  for (const ColrVarAxis& ax : axes) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &ax.value, sizeof(bits));
    h = (h ^ ax.tag) * 1099511628211ULL;
    h = (h ^ bits) * 1099511628211ULL;
  }
  return h;
}

class GlobalSkTypefaceCache {
 public:
  sk_sp<SkTypeface> get_or_create(const ColrGlyphRequest& req) {
    if (req.font_bytes.empty()) {
      return nullptr;
    }
    const std::uint64_t axes_h = hash_var_axes(req.var_axes);
    const TypefaceCacheKey key{req.face_cache_id, req.face_index, axes_h};

    if (req.face_cache_id != 0) {
      std::lock_guard<std::mutex> lock(mu_);
      if (auto it = index_.find(key); it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
      }
    }

    sk_sp<SkFontMgr> mgr = colr_font_mgr();
    if (!mgr) {
      return nullptr;
    }
    sk_sp<SkData> data = SkData::MakeWithCopy(req.font_bytes.data(), req.font_bytes.size());
    sk_sp<SkTypeface> tf = mgr->makeFromData(std::move(data), static_cast<int>(req.face_index));
    if (!tf) {
      return nullptr;
    }
    if (!req.var_axes.empty()) {
      std::vector<SkFontArguments::VariationPosition::Coordinate> coords;
      coords.reserve(req.var_axes.size());
      for (const ColrVarAxis& ax : req.var_axes) {
        coords.push_back(SkFontArguments::VariationPosition::Coordinate{ax.tag, ax.value});
      }
      SkFontArguments args;
      args.setCollectionIndex(static_cast<int>(req.face_index));
      args.setVariationDesignPosition(
          SkFontArguments::VariationPosition{coords.data(), static_cast<int>(coords.size())});
      if (sk_sp<SkTypeface> cloned = tf->makeClone(args)) {
        tf = std::move(cloned);
      }
    }

    if (req.face_cache_id != 0) {
      std::lock_guard<std::mutex> lock(mu_);
      if (auto it = index_.find(key); it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
      }
      lru_.emplace_front(key, tf);
      index_.emplace(key, lru_.begin());
      while (lru_.size() > kMaxCachedTypefaces) {
        index_.erase(lru_.back().first);
        lru_.pop_back();
      }
    }
    return tf;
  }

  void clear() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    index_.clear();
    lru_.clear();
  }

 private:
  std::mutex mu_;
  using Entry = std::pair<TypefaceCacheKey, sk_sp<SkTypeface>>;
  std::list<Entry> lru_;
  std::unordered_map<TypefaceCacheKey, std::list<Entry>::iterator, TypefaceCacheKeyHash> index_;
};

GlobalSkTypefaceCache& global_typeface_cache() {
  static GlobalSkTypefaceCache cache;
  return cache;
}

class ThreadLocalColrFtCache {
 public:
  ThreadLocalColrFtCache() { FT_Init_FreeType(&lib_); }
  ~ThreadLocalColrFtCache() {
    for (Entry& e : lru_) {
      if (e.face != nullptr) {
        FT_Done_Face(e.face);
      }
    }
    lru_.clear();
    index_.clear();
    if (lib_ != nullptr) {
      FT_Done_FreeType(lib_);
      lib_ = nullptr;
    }
  }

  FT_Library library() const noexcept { return lib_; }

  FT_Face get_face(std::uint64_t cache_id, std::span<const std::uint8_t> bytes,
                   std::uint32_t face_index) {
    if (lib_ == nullptr || bytes.empty()) {
      return nullptr;
    }
    const std::uint64_t combined_key =
        (cache_id != 0) ? ((cache_id << 8U) ^ static_cast<std::uint64_t>(face_index)) : 0ULL;
    if (combined_key != 0) {
      if (auto it = index_.find(combined_key); it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->face;
      }
    }

    std::vector<std::uint8_t> copy(bytes.begin(), bytes.end());
    FT_Face face = nullptr;
    if (FT_New_Memory_Face(lib_, copy.data(), static_cast<FT_Long>(copy.size()),
                           static_cast<FT_Long>(face_index), &face) != 0 ||
        face == nullptr) {
      return nullptr;
    }

    if (combined_key == 0) {
      // Ephemeral uncached face: evict oldest transient slot above cap.
      transient_.push_back(Entry{0, std::move(copy), face});
      while (transient_.size() > 4U) {
        if (transient_.front().face != nullptr) {
          FT_Done_Face(transient_.front().face);
        }
        transient_.pop_front();
      }
      return face;
    }

    lru_.push_front(Entry{combined_key, std::move(copy), face});
    index_.emplace(combined_key, lru_.begin());
    while (lru_.size() > kThreadLocalFtCacheCap) {
      if (lru_.back().face != nullptr) {
        FT_Done_Face(lru_.back().face);
      }
      index_.erase(lru_.back().key);
      lru_.pop_back();
    }
    return face;
  }

 private:
  struct Entry {
    std::uint64_t key = 0;
    std::vector<std::uint8_t> storage;
    FT_Face face = nullptr;
  };
  FT_Library lib_ = nullptr;
  std::list<Entry> lru_;
  std::list<Entry> transient_;
  std::unordered_map<std::uint64_t, std::list<Entry>::iterator> index_;
};

ThreadLocalColrFtCache& tl_colr_ft() {
  thread_local ThreadLocalColrFtCache cache;
  return cache;
}

void apply_ft_var_axes(FT_Library lib, FT_Face face, std::span<const ColrVarAxis> axes) {
  FT_MM_Var* mm_var = nullptr;
  if (FT_Get_MM_Var(face, &mm_var) != 0 || mm_var == nullptr) {
    return;
  }
  std::vector<FT_Fixed> coords(mm_var->num_axis);
  for (FT_UInt i = 0; i < mm_var->num_axis; ++i) {
    coords[i] = mm_var->axis[i].def;
    for (const ColrVarAxis& ax : axes) {
      if (mm_var->axis[i].tag == ax.tag) {
        coords[i] = static_cast<FT_Fixed>(std::llround(ax.value * 65536.0F));
        break;
      }
    }
  }
  FT_Set_Var_Design_Coordinates(face, mm_var->num_axis, coords.data());
  FT_Done_MM_Var(lib, mm_var);
}

int outline_move_to(const FT_Vector* to, void* user) {
  auto* path = static_cast<SkPath*>(user);
  path->moveTo(static_cast<float>(to->x), static_cast<float>(to->y));
  return 0;
}

int outline_line_to(const FT_Vector* to, void* user) {
  auto* path = static_cast<SkPath*>(user);
  path->lineTo(static_cast<float>(to->x), static_cast<float>(to->y));
  return 0;
}

int outline_conic_to(const FT_Vector* ctrl, const FT_Vector* to, void* user) {
  auto* path = static_cast<SkPath*>(user);
  path->quadTo(static_cast<float>(ctrl->x), static_cast<float>(ctrl->y),
               static_cast<float>(to->x), static_cast<float>(to->y));
  return 0;
}

int outline_cubic_to(const FT_Vector* c1, const FT_Vector* c2, const FT_Vector* to, void* user) {
  auto* path = static_cast<SkPath*>(user);
  path->cubicTo(static_cast<float>(c1->x), static_cast<float>(c1->y),
                static_cast<float>(c2->x), static_cast<float>(c2->y),
                static_cast<float>(to->x), static_cast<float>(to->y));
  return 0;
}

bool extract_unscaled_glyph_path(FT_Face face, FT_UInt glyph_id, SkPath& out_path) {
  if (FT_Load_Glyph(face, glyph_id, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP) != 0 ||
      face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
    return false;
  }
  FT_Outline& outline = face->glyph->outline;
  if (outline.n_points <= 0 || outline.n_contours <= 0) {
    return false;
  }
  FT_Outline_Funcs funcs{};
  funcs.move_to = &outline_move_to;
  funcs.line_to = &outline_line_to;
  funcs.conic_to = &outline_conic_to;
  funcs.cubic_to = &outline_cubic_to;
  funcs.shift = 0;
  funcs.delta = 0;

  out_path.reset();
  if ((static_cast<unsigned int>(outline.flags) &
       static_cast<unsigned int>(FT_OUTLINE_EVEN_ODD_FILL)) != 0U) {
    out_path.setFillType(SkPathFillType::kEvenOdd);
  } else {
    out_path.setFillType(SkPathFillType::kWinding);
  }
  return FT_Outline_Decompose(&outline, &funcs, &out_path) == 0;
}

float ft_fixed_to_f(FT_Fixed v) noexcept {
  return static_cast<float>(v) / 65536.0F;
}

float ft_f2dot14_to_f(FT_F2Dot14 v) noexcept {
  return std::clamp(static_cast<float>(v) / 16384.0F, 0.0F, 1.0F);
}

SkColor4f resolve_cpal_color(const FT_Palette_Data& pal_data, const FT_Color* palette,
                             FT_UInt16 color_index, FT_F2Dot14 alpha_f2dot14,
                             const ColrGlyphRequest& req) noexcept {
  float r = static_cast<float>(req.fg_r) / 255.0F;
  float g = static_cast<float>(req.fg_g) / 255.0F;
  float b = static_cast<float>(req.fg_b) / 255.0F;
  float a = static_cast<float>(req.fg_a) / 255.0F;
  if (color_index != 0xFFFFU && palette != nullptr && color_index < pal_data.num_palette_entries) {
    const FT_Color& c = palette[color_index];
    r = static_cast<float>(c.red) / 255.0F;
    g = static_cast<float>(c.green) / 255.0F;
    b = static_cast<float>(c.blue) / 255.0F;
    a = static_cast<float>(c.alpha) / 255.0F;
  }
  return SkColor4f{r, g, b, std::clamp(a * ft_f2dot14_to_f(alpha_f2dot14), 0.0F, 1.0F)};
}

SkTileMode to_sk_tile_mode(FT_PaintExtend ext) noexcept {
  switch (ext) {
    case FT_COLR_PAINT_EXTEND_REPEAT:
      return SkTileMode::kRepeat;
    case FT_COLR_PAINT_EXTEND_REFLECT:
      return SkTileMode::kMirror;
    case FT_COLR_PAINT_EXTEND_PAD:
    default:
      return SkTileMode::kClamp;
  }
}

SkBlendMode to_sk_colr_blend(FT_Composite_Mode mode) noexcept {
  switch (mode) {
    case FT_COLR_COMPOSITE_CLEAR:
      return SkBlendMode::kClear;
    case FT_COLR_COMPOSITE_SRC:
      return SkBlendMode::kSrc;
    case FT_COLR_COMPOSITE_DEST:
      return SkBlendMode::kDst;
    case FT_COLR_COMPOSITE_SRC_OVER:
      return SkBlendMode::kSrcOver;
    case FT_COLR_COMPOSITE_DEST_OVER:
      return SkBlendMode::kDstOver;
    case FT_COLR_COMPOSITE_SRC_IN:
      return SkBlendMode::kSrcIn;
    case FT_COLR_COMPOSITE_DEST_IN:
      return SkBlendMode::kDstIn;
    case FT_COLR_COMPOSITE_SRC_OUT:
      return SkBlendMode::kSrcOut;
    case FT_COLR_COMPOSITE_DEST_OUT:
      return SkBlendMode::kDstOut;
    case FT_COLR_COMPOSITE_SRC_ATOP:
      return SkBlendMode::kSrcATop;
    case FT_COLR_COMPOSITE_DEST_ATOP:
      return SkBlendMode::kDstATop;
    case FT_COLR_COMPOSITE_XOR:
      return SkBlendMode::kXor;
    case FT_COLR_COMPOSITE_PLUS:
      return SkBlendMode::kPlus;
    case FT_COLR_COMPOSITE_SCREEN:
      return SkBlendMode::kScreen;
    case FT_COLR_COMPOSITE_OVERLAY:
      return SkBlendMode::kOverlay;
    case FT_COLR_COMPOSITE_DARKEN:
      return SkBlendMode::kDarken;
    case FT_COLR_COMPOSITE_LIGHTEN:
      return SkBlendMode::kLighten;
    case FT_COLR_COMPOSITE_COLOR_DODGE:
      return SkBlendMode::kColorDodge;
    case FT_COLR_COMPOSITE_COLOR_BURN:
      return SkBlendMode::kColorBurn;
    case FT_COLR_COMPOSITE_HARD_LIGHT:
      return SkBlendMode::kHardLight;
    case FT_COLR_COMPOSITE_SOFT_LIGHT:
      return SkBlendMode::kSoftLight;
    case FT_COLR_COMPOSITE_DIFFERENCE:
      return SkBlendMode::kDifference;
    case FT_COLR_COMPOSITE_EXCLUSION:
      return SkBlendMode::kExclusion;
    case FT_COLR_COMPOSITE_MULTIPLY:
      return SkBlendMode::kMultiply;
    case FT_COLR_COMPOSITE_HSL_HUE:
      return SkBlendMode::kHue;
    case FT_COLR_COMPOSITE_HSL_SATURATION:
      return SkBlendMode::kSaturation;
    case FT_COLR_COMPOSITE_HSL_COLOR:
      return SkBlendMode::kColor;
    case FT_COLR_COMPOSITE_HSL_LUMINOSITY:
      return SkBlendMode::kLuminosity;
    case FT_COLR_COMPOSITE_MAX:
    default:
      return SkBlendMode::kSrcOver;
  }
}

struct ParsedStops {
  std::vector<SkColor4f> colors;
  std::vector<SkScalar> offsets;
  float min_stop = 0.0F;
  float max_stop = 1.0F;
};

bool collect_color_stops(FT_Face face, FT_ColorLine colorline, const FT_Palette_Data& pal_data,
                         const FT_Color* palette, const ColrGlyphRequest& req, ParsedStops& out) {
  struct RawStop {
    float offset = 0.0F;
    SkColor4f color{};
  };
  std::vector<RawStop> raw;
  FT_ColorStop stop{};
  while (FT_Get_Colorline_Stops(face, &stop, &colorline.color_stop_iterator) != 0) {
    raw.push_back(RawStop{
        ft_fixed_to_f(stop.stop_offset),
        resolve_cpal_color(pal_data, palette, stop.color.palette_index, stop.color.alpha, req),
    });
  }
  if (raw.empty()) {
    return false;
  }
  std::stable_sort(raw.begin(), raw.end(),
                   [](const RawStop& a, const RawStop& b) { return a.offset < b.offset; });
  if (raw.size() == 1U) {
    raw.push_back(raw.front());
  }

  out.min_stop = raw.front().offset;
  out.max_stop = raw.back().offset;
  const float span = out.max_stop - out.min_stop;
  out.colors.reserve(raw.size());
  out.offsets.reserve(raw.size());
  for (const RawStop& rs : raw) {
    out.colors.push_back(rs.color);
    const float norm = (span > 1e-6F) ? std::clamp((rs.offset - out.min_stop) / span, 0.0F, 1.0F)
                                      : 0.0F;
    out.offsets.push_back(norm);
  }
  return true;
}

struct ColrV1DrawContext {
  FT_Face face = nullptr;
  FT_Palette_Data pal_data{};
  const FT_Color* palette = nullptr;
  const ColrGlyphRequest* req = nullptr;
  std::vector<FT_UInt> active_colr_glyphs;
};

void render_colr_v1_paint(ColrV1DrawContext& ctx, SkCanvas* canvas, FT_OpaquePaint opaque_paint,
                          int depth) {
  if (depth > kMaxColrRecursionDepth || canvas == nullptr) {
    return;
  }
  FT_COLR_Paint paint{};  // NOLINT(bugprone-invalid-enum-default-initialization)
  if (FT_Get_Paint(ctx.face, opaque_paint, &paint) == 0) {
    return;
  }

  switch (paint.format) {
    case FT_COLR_PAINTFORMAT_COLR_LAYERS: {
      FT_LayerIterator iter = paint.u.colr_layers.layer_iterator;
      FT_OpaquePaint child{};
      while (FT_Get_Paint_Layers(ctx.face, &iter, &child) != 0) {
        render_colr_v1_paint(ctx, canvas, child, depth + 1);
      }
      break;
    }

    case FT_COLR_PAINTFORMAT_SOLID: {
      SkPaint sk_paint;
      sk_paint.setAntiAlias(true);
      sk_paint.setColor4f(
          resolve_cpal_color(ctx.pal_data, ctx.palette, paint.u.solid.color.palette_index,
                             paint.u.solid.color.alpha, *ctx.req),
          SkColorSpace::MakeSRGB().get());
      canvas->drawPaint(sk_paint);
      break;
    }

    case FT_COLR_PAINTFORMAT_LINEAR_GRADIENT: {
      ParsedStops stops;
      if (!collect_color_stops(ctx.face, paint.u.linear_gradient.colorline, ctx.pal_data,
                               ctx.palette, *ctx.req, stops)) {
        break;
      }
      const SkPoint p0 = SkPoint::Make(ft_fixed_to_f(paint.u.linear_gradient.p0.x),
                                       ft_fixed_to_f(paint.u.linear_gradient.p0.y));
      const SkPoint p1 = SkPoint::Make(ft_fixed_to_f(paint.u.linear_gradient.p1.x),
                                       ft_fixed_to_f(paint.u.linear_gradient.p1.y));
      const SkPoint p2 = SkPoint::Make(ft_fixed_to_f(paint.u.linear_gradient.p2.x),
                                       ft_fixed_to_f(paint.u.linear_gradient.p2.y));

      // Project p1 - p0 perpendicular to p2 - p0 per OpenType COLRv1 LinearGradient spec.
      SkPoint end_pt = p1;
      const SkVector v_rot = p2 - p0;
      const float rot_len2 = v_rot.dot(v_rot);
      if (rot_len2 > 1e-6F) {
        const SkVector perp{-v_rot.fY, v_rot.fX};
        const float perp_len2 = perp.dot(perp);
        if (perp_len2 > 1e-6F) {
          const float proj = (p1 - p0).dot(perp) / perp_len2;
          end_pt = SkPoint::Make(p0.fX + perp.fX * proj, p0.fY + perp.fY * proj);
        }
      }

      const SkVector dir = end_pt - p0;
      const SkPoint pts[2] = {
          SkPoint::Make(p0.fX + dir.fX * stops.min_stop, p0.fY + dir.fY * stops.min_stop),
          SkPoint::Make(p0.fX + dir.fX * stops.max_stop, p0.fY + dir.fY * stops.max_stop),
      };
      sk_sp<SkShader> shader = SkGradientShader::MakeLinear(
          pts, stops.colors.data(), SkColorSpace::MakeSRGB(), stops.offsets.data(),
          static_cast<int>(stops.colors.size()),
          to_sk_tile_mode(paint.u.linear_gradient.colorline.extend));
      if (shader) {
        SkPaint sk_paint;
        sk_paint.setAntiAlias(true);
        sk_paint.setShader(std::move(shader));
        canvas->drawPaint(sk_paint);
      }
      break;
    }

    case FT_COLR_PAINTFORMAT_RADIAL_GRADIENT: {
      ParsedStops stops;
      if (!collect_color_stops(ctx.face, paint.u.radial_gradient.colorline, ctx.pal_data,
                               ctx.palette, *ctx.req, stops)) {
        break;
      }
      const SkPoint c0 = SkPoint::Make(ft_fixed_to_f(paint.u.radial_gradient.c0.x),
                                       ft_fixed_to_f(paint.u.radial_gradient.c0.y));
      const SkPoint c1 = SkPoint::Make(ft_fixed_to_f(paint.u.radial_gradient.c1.x),
                                       ft_fixed_to_f(paint.u.radial_gradient.c1.y));
      const float r0 = std::max(0.0F, ft_fixed_to_f(paint.u.radial_gradient.r0));
      const float r1 = std::max(0.0F, ft_fixed_to_f(paint.u.radial_gradient.r1));

      const SkPoint start_c =
          SkPoint::Make(c0.fX + (c1.fX - c0.fX) * stops.min_stop,
                        c0.fY + (c1.fY - c0.fY) * stops.min_stop);
      const SkPoint end_c =
          SkPoint::Make(c0.fX + (c1.fX - c0.fX) * stops.max_stop,
                        c0.fY + (c1.fY - c0.fY) * stops.max_stop);
      const float start_r = std::max(0.0F, r0 + (r1 - r0) * stops.min_stop);
      const float end_r = std::max(0.0F, r0 + (r1 - r0) * stops.max_stop);

      sk_sp<SkShader> shader = SkGradientShader::MakeTwoPointConical(
          start_c, start_r, end_c, end_r, stops.colors.data(), SkColorSpace::MakeSRGB(),
          stops.offsets.data(), static_cast<int>(stops.colors.size()),
          to_sk_tile_mode(paint.u.radial_gradient.colorline.extend));
      if (shader) {
        SkPaint sk_paint;
        sk_paint.setAntiAlias(true);
        sk_paint.setShader(std::move(shader));
        canvas->drawPaint(sk_paint);
      }
      break;
    }

    case FT_COLR_PAINTFORMAT_SWEEP_GRADIENT: {
      ParsedStops stops;
      if (!collect_color_stops(ctx.face, paint.u.sweep_gradient.colorline, ctx.pal_data,
                               ctx.palette, *ctx.req, stops)) {
        break;
      }
      const float cx = ft_fixed_to_f(paint.u.sweep_gradient.center.x);
      const float cy = ft_fixed_to_f(paint.u.sweep_gradient.center.y);
      // OpenType COLRv1 sweep angles: [-180..540] encoded as angle/180 in 16.16, 0° = +X CCW.
      float a0 = (ft_fixed_to_f(paint.u.sweep_gradient.start_angle) + 1.0F) * 180.0F;
      float a1 = (ft_fixed_to_f(paint.u.sweep_gradient.end_angle) + 1.0F) * 180.0F;
      // FreeType ftcolor already normalizes raw F2Dot14 + 1.0? Check: in FT_PaintSweepGradient
      // ftcolor stores fixed (degrees / 180.0) directly without +1 bias!
      a0 = ft_fixed_to_f(paint.u.sweep_gradient.start_angle) * 180.0F;
      a1 = ft_fixed_to_f(paint.u.sweep_gradient.end_angle) * 180.0F;
      if (a1 < a0) {
        std::swap(a0, a1);
        std::reverse(stops.colors.begin(), stops.colors.end());
        for (SkScalar& off : stops.offsets) {
          off = 1.0F - off;
        }
        std::reverse(stops.offsets.begin(), stops.offsets.end());
      }
      if (std::fabs(a1 - a0) < 1e-4F) {
        a1 = a0 + 360.0F;
      }
      sk_sp<SkShader> shader = SkGradientShader::MakeSweep(
          cx, cy, stops.colors.data(), SkColorSpace::MakeSRGB(), stops.offsets.data(),
          static_cast<int>(stops.colors.size()),
          to_sk_tile_mode(paint.u.sweep_gradient.colorline.extend), a0, a1, 0U, nullptr);
      if (shader) {
        SkPaint sk_paint;
        sk_paint.setAntiAlias(true);
        sk_paint.setShader(std::move(shader));
        canvas->drawPaint(sk_paint);
      }
      break;
    }

    case FT_COLR_PAINTFORMAT_GLYPH: {
      SkPath glyph_path;
      if (!extract_unscaled_glyph_path(ctx.face, paint.u.glyph.glyphID, glyph_path)) {
        break;
      }
      // Fast-path: direct anti-aliased drawPath when child paint is PaintSolid.
      FT_COLR_Paint child_paint{};  // NOLINT(bugprone-invalid-enum-default-initialization)
      if (FT_Get_Paint(ctx.face, paint.u.glyph.paint, &child_paint) != 0 &&
          child_paint.format == FT_COLR_PAINTFORMAT_SOLID) {
        SkPaint sk_paint;
        sk_paint.setAntiAlias(true);
        sk_paint.setStyle(SkPaint::kFill_Style);
        sk_paint.setColor4f(
            resolve_cpal_color(ctx.pal_data, ctx.palette,
                               child_paint.u.solid.color.palette_index,
                               child_paint.u.solid.color.alpha, *ctx.req),
            SkColorSpace::MakeSRGB().get());
        canvas->drawPath(glyph_path, sk_paint);
        break;
      }
      canvas->save();
      canvas->clipPath(glyph_path, /*doAntiAlias=*/true);
      render_colr_v1_paint(ctx, canvas, paint.u.glyph.paint, depth + 1);
      canvas->restore();
      break;
    }

    case FT_COLR_PAINTFORMAT_COLR_GLYPH: {
      const FT_UInt sub_gid = paint.u.colr_glyph.glyphID;
      if (std::find(ctx.active_colr_glyphs.begin(), ctx.active_colr_glyphs.end(), sub_gid) !=
          ctx.active_colr_glyphs.end()) {
        break;  // Cycle guard
      }
      FT_OpaquePaint sub_root{nullptr, 0};
      if (FT_Get_Color_Glyph_Paint(ctx.face, sub_gid, FT_COLOR_NO_ROOT_TRANSFORM, &sub_root) != 0) {
        ctx.active_colr_glyphs.push_back(sub_gid);
        render_colr_v1_paint(ctx, canvas, sub_root, depth + 1);
        ctx.active_colr_glyphs.pop_back();
      }
      break;
    }

    case FT_COLR_PAINTFORMAT_TRANSFORM: {
      const FT_Affine23& a = paint.u.transform.affine;
      const SkMatrix m = SkMatrix::MakeAll(
          ft_fixed_to_f(a.xx), ft_fixed_to_f(a.xy), ft_fixed_to_f(a.dx),
          ft_fixed_to_f(a.yx), ft_fixed_to_f(a.yy), ft_fixed_to_f(a.dy),
          0.0F, 0.0F, 1.0F);
      canvas->save();
      canvas->concat(m);
      render_colr_v1_paint(ctx, canvas, paint.u.transform.paint, depth + 1);
      canvas->restore();
      break;
    }

    case FT_COLR_PAINTFORMAT_TRANSLATE: {
      canvas->save();
      canvas->translate(ft_fixed_to_f(paint.u.translate.dx), ft_fixed_to_f(paint.u.translate.dy));
      render_colr_v1_paint(ctx, canvas, paint.u.translate.paint, depth + 1);
      canvas->restore();
      break;
    }

    case FT_COLR_PAINTFORMAT_SCALE: {
      const float sx = ft_fixed_to_f(paint.u.scale.scale_x);
      const float sy = ft_fixed_to_f(paint.u.scale.scale_y);
      const float cx = ft_fixed_to_f(paint.u.scale.center_x);
      const float cy = ft_fixed_to_f(paint.u.scale.center_y);
      canvas->save();
      canvas->translate(cx, cy);
      canvas->scale(sx, sy);
      canvas->translate(-cx, -cy);
      render_colr_v1_paint(ctx, canvas, paint.u.scale.paint, depth + 1);
      canvas->restore();
      break;
    }

    case FT_COLR_PAINTFORMAT_ROTATE: {
      const float deg = ft_fixed_to_f(paint.u.rotate.angle) * 180.0F;
      const float cx = ft_fixed_to_f(paint.u.rotate.center_x);
      const float cy = ft_fixed_to_f(paint.u.rotate.center_y);
      canvas->save();
      canvas->rotate(deg, cx, cy);
      render_colr_v1_paint(ctx, canvas, paint.u.rotate.paint, depth + 1);
      canvas->restore();
      break;
    }

    case FT_COLR_PAINTFORMAT_SKEW: {
      const float x_rad = ft_fixed_to_f(paint.u.skew.x_skew_angle) * kPiF;
      const float y_rad = ft_fixed_to_f(paint.u.skew.y_skew_angle) * kPiF;
      const float cx = ft_fixed_to_f(paint.u.skew.center_x);
      const float cy = ft_fixed_to_f(paint.u.skew.center_y);
      canvas->save();
      canvas->translate(cx, cy);
      SkMatrix skew_m = SkMatrix::Skew(-std::tan(x_rad), std::tan(y_rad));
      canvas->concat(skew_m);
      canvas->translate(-cx, -cy);
      render_colr_v1_paint(ctx, canvas, paint.u.skew.paint, depth + 1);
      canvas->restore();
      break;
    }

    case FT_COLR_PAINTFORMAT_COMPOSITE: {
      canvas->saveLayer(nullptr, nullptr);
      render_colr_v1_paint(ctx, canvas, paint.u.composite.backdrop_paint, depth + 1);
      SkPaint comp_paint;
      comp_paint.setBlendMode(to_sk_colr_blend(paint.u.composite.composite_mode));
      canvas->saveLayer(nullptr, &comp_paint);
      render_colr_v1_paint(ctx, canvas, paint.u.composite.source_paint, depth + 1);
      canvas->restore();
      canvas->restore();
      break;
    }

    default:
      break;
  }
}

std::optional<ColrGlyphBitmap> rasterize_via_sk_typeface_fallback(const ColrGlyphRequest& req) {
  sk_sp<SkTypeface> tf = global_typeface_cache().get_or_create(req);
  if (!tf) {
    return std::nullopt;
  }
  SkFont font(std::move(tf), static_cast<SkScalar>(req.px_size));
  font.setEdging(SkFont::Edging::kAntiAlias);
  font.setSubpixel(true);

  const SkGlyphID gid = static_cast<SkGlyphID>(req.glyph_id);
  SkRect bounds{};
  font.getBounds(&gid, 1, &bounds, nullptr);
  if (bounds.isEmpty() || !std::isfinite(bounds.width()) || !std::isfinite(bounds.height())) {
    return std::nullopt;
  }

  const int left_px = static_cast<int>(std::floor(bounds.left() + req.subpixel_offset_x)) - 1;
  const int top_px = static_cast<int>(std::floor(bounds.top())) - 1;
  const int right_px = static_cast<int>(std::ceil(bounds.right() + req.subpixel_offset_x)) + 1;
  const int bottom_px = static_cast<int>(std::ceil(bounds.bottom())) + 1;
  const int w = std::clamp(right_px - left_px, 1, 1024);
  const int h = std::clamp(bottom_px - top_px, 1, 1024);

  ColrGlyphBitmap out;
  out.width = w;
  out.height = h;
  out.bearing_x = left_px;
  out.bearing_y = -top_px;
  out.premul_rgba8.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U, 0U);

  const SkImageInfo info = SkImageInfo::Make(w, h, kRGBA_8888_SkColorType, kPremul_SkAlphaType,
                                             SkColorSpace::MakeSRGB());
  sk_sp<SkSurface> surf =
      SkSurfaces::WrapPixels(info, out.premul_rgba8.data(), static_cast<std::size_t>(w) * 4U);
  if (!surf) {
    return std::nullopt;
  }

  SkCanvas* canvas = surf->getCanvas();
  canvas->clear(SK_ColorTRANSPARENT);
  SkPaint paint;
  paint.setAntiAlias(true);
  paint.setColor(SkColorSetARGB(req.fg_a, req.fg_r, req.fg_g, req.fg_b));
  const SkPoint pos =
      SkPoint::Make(static_cast<float>(-left_px) + req.subpixel_offset_x, static_cast<float>(-top_px));
  canvas->drawGlyphs(1, &gid, &pos, SkPoint::Make(0.0F, 0.0F), font, paint);

  bool any_nonzero = false;
  for (std::size_t i = 3; i < out.premul_rgba8.size(); i += 4) {
    if (out.premul_rgba8[i] > 0U) {
      any_nonzero = true;
      break;
    }
  }
  if (!any_nonzero) {
    return std::nullopt;
  }
  return out;
}

}  // namespace

std::optional<ColrGlyphBitmap> rasterize_colr_glyph(const ColrGlyphRequest& request) {
  if (request.font_bytes.empty() || request.px_size == 0) {
    return std::nullopt;
  }

  ThreadLocalColrFtCache& ft_ctx = tl_colr_ft();
  FT_Face face =
      ft_ctx.get_face(request.face_cache_id, request.font_bytes, request.face_index);
  if (face == nullptr) {
    return std::nullopt;
  }

  FT_Set_Pixel_Sizes(face, 0, request.px_size);
  if (!request.var_axes.empty()) {
    apply_ft_var_axes(ft_ctx.library(), face, request.var_axes);
  }

  FT_Palette_Data pal_data{};
  FT_Color* palette = nullptr;
  const bool has_cpal =
      (FT_Palette_Data_Get(face, &pal_data) == 0 &&
       FT_Palette_Select(
           face,
           request.palette_index < pal_data.num_palettes ? request.palette_index : 0U,
           &palette) == 0 &&
       palette != nullptr);

  if (has_cpal && face->units_per_EM > 0) {
    const float font_to_px =
        static_cast<float>(request.px_size) / static_cast<float>(face->units_per_EM);

    // 1. Prefer OpenType COLRv1 paint graph when present for this glyph.
    FT_OpaquePaint root_v1{nullptr, 0};
    if (FT_Get_Color_Glyph_Paint(face, request.glyph_id, FT_COLOR_NO_ROOT_TRANSFORM, &root_v1) !=
        0) {
      // Determine pixel bounds from COLRv1 ClipBox if present, else generous [ -0.5em .. +1.5em ].
      float min_x = -0.5F * static_cast<float>(request.px_size);
      float max_x = 1.5F * static_cast<float>(request.px_size);
      float min_y = -1.25F * static_cast<float>(request.px_size);
      float max_y = 0.55F * static_cast<float>(request.px_size);

      FT_ClipBox cbox{};
      if (FT_Get_Color_Glyph_ClipBox(face, request.glyph_id, &cbox) != 0) {
        const float xs[4] = {
            static_cast<float>(cbox.bottom_left.x) / 64.0F,
            static_cast<float>(cbox.top_left.x) / 64.0F,
            static_cast<float>(cbox.top_right.x) / 64.0F,
            static_cast<float>(cbox.bottom_right.x) / 64.0F,
        };
        const float ys[4] = {
            -static_cast<float>(cbox.bottom_left.y) / 64.0F,
            -static_cast<float>(cbox.top_left.y) / 64.0F,
            -static_cast<float>(cbox.top_right.y) / 64.0F,
            -static_cast<float>(cbox.bottom_right.y) / 64.0F,
        };
        min_x = *std::min_element(std::begin(xs), std::end(xs));
        max_x = *std::max_element(std::begin(xs), std::end(xs));
        min_y = *std::min_element(std::begin(ys), std::end(ys));
        max_y = *std::max_element(std::begin(ys), std::end(ys));
      } else if (FT_Load_Glyph(face, request.glyph_id, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP) == 0 &&
                 face->glyph->format == FT_GLYPH_FORMAT_OUTLINE &&
                 face->glyph->outline.n_points > 0) {
        FT_BBox bbox{};
        if (FT_Outline_Get_BBox(&face->glyph->outline, &bbox) == 0 && bbox.xMax > bbox.xMin &&
            bbox.yMax > bbox.yMin) {
          min_x = static_cast<float>(bbox.xMin) * font_to_px;
          max_x = static_cast<float>(bbox.xMax) * font_to_px;
          min_y = -static_cast<float>(bbox.yMax) * font_to_px;
          max_y = -static_cast<float>(bbox.yMin) * font_to_px;
        }
      }

      const int left_px = static_cast<int>(std::floor(min_x + request.subpixel_offset_x)) - 2;
      const int top_px = static_cast<int>(std::floor(min_y)) - 2;
      const int right_px = static_cast<int>(std::ceil(max_x + request.subpixel_offset_x)) + 2;
      const int bottom_px = static_cast<int>(std::ceil(max_y)) + 2;
      const int w = std::clamp(right_px - left_px, 4, 1024);
      const int h = std::clamp(bottom_px - top_px, 4, 1024);

      ColrGlyphBitmap out;
      out.width = w;
      out.height = h;
      out.bearing_x = left_px;
      out.bearing_y = -top_px;
      out.premul_rgba8.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U, 0U);

      const SkImageInfo info = SkImageInfo::Make(w, h, kRGBA_8888_SkColorType, kPremul_SkAlphaType,
                                                 SkColorSpace::MakeSRGB());
      sk_sp<SkSurface> surf =
          SkSurfaces::WrapPixels(info, out.premul_rgba8.data(), static_cast<std::size_t>(w) * 4U);
      if (!surf) {
        return std::nullopt;
      }

      SkCanvas* canvas = surf->getCanvas();
      canvas->clear(SK_ColorTRANSPARENT);
      canvas->save();
      canvas->translate(static_cast<float>(-left_px) + request.subpixel_offset_x,
                        static_cast<float>(-top_px));
      canvas->scale(font_to_px, -font_to_px);

      ColrV1DrawContext draw_ctx;
      draw_ctx.face = face;
      draw_ctx.pal_data = pal_data;
      draw_ctx.palette = palette;
      draw_ctx.req = &request;
      draw_ctx.active_colr_glyphs.push_back(request.glyph_id);
      render_colr_v1_paint(draw_ctx, canvas, root_v1, 0);
      canvas->restore();
      return out;
    }

    // 2. OpenType COLRv0 layered color glyph.
    FT_LayerIterator v0_iter{};
    v0_iter.p = nullptr;
    FT_UInt layer_gid = 0;
    FT_UInt layer_cidx = 0;
    if (FT_Get_Color_Glyph_Layer(face, request.glyph_id, &layer_gid, &layer_cidx, &v0_iter) != 0) {
      struct LayerItem {
        SkPath path;
        SkColor4f color;
      };
      std::vector<LayerItem> layers;
      SkRect union_bounds = SkRect::MakeEmpty();

      v0_iter.p = nullptr;
      while (FT_Get_Color_Glyph_Layer(face, request.glyph_id, &layer_gid, &layer_cidx, &v0_iter) !=
             0) {
        SkPath p;
        if (!extract_unscaled_glyph_path(face, layer_gid, p)) {
          continue;
        }
        const SkRect b = p.getBounds();
        if (!b.isEmpty()) {
          union_bounds.join(b);
        }
        const SkColor4f col = resolve_cpal_color(pal_data, palette,
                                                 static_cast<FT_UInt16>(layer_cidx), 16384, request);
        layers.push_back(LayerItem{p, col});
      }

      if (!layers.empty() && !union_bounds.isEmpty()) {
        const float min_x = union_bounds.left() * font_to_px;
        const float max_x = union_bounds.right() * font_to_px;
        const float min_y = -union_bounds.bottom() * font_to_px;
        const float max_y = -union_bounds.top() * font_to_px;

        const int left_px = static_cast<int>(std::floor(min_x + request.subpixel_offset_x)) - 2;
        const int top_px = static_cast<int>(std::floor(min_y)) - 2;
        const int right_px = static_cast<int>(std::ceil(max_x + request.subpixel_offset_x)) + 2;
        const int bottom_px = static_cast<int>(std::ceil(max_y)) + 2;
        const int w = std::clamp(right_px - left_px, 4, 1024);
        const int h = std::clamp(bottom_px - top_px, 4, 1024);

        ColrGlyphBitmap out;
        out.width = w;
        out.height = h;
        out.bearing_x = left_px;
        out.bearing_y = -top_px;
        out.premul_rgba8.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U,
                                0U);

        const SkImageInfo info = SkImageInfo::Make(w, h, kRGBA_8888_SkColorType,
                                                   kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
        sk_sp<SkSurface> surf =
            SkSurfaces::WrapPixels(info, out.premul_rgba8.data(), static_cast<std::size_t>(w) * 4U);
        if (!surf) {
          return std::nullopt;
        }

        SkCanvas* canvas = surf->getCanvas();
        canvas->clear(SK_ColorTRANSPARENT);
        canvas->save();
        canvas->translate(static_cast<float>(-left_px) + request.subpixel_offset_x,
                          static_cast<float>(-top_px));
        canvas->scale(font_to_px, -font_to_px);
        for (const LayerItem& item : layers) {
          SkPaint sk_paint;
          sk_paint.setAntiAlias(true);
          sk_paint.setStyle(SkPaint::kFill_Style);
          sk_paint.setColor4f(item.color, SkColorSpace::MakeSRGB().get());
          canvas->drawPath(item.path, sk_paint);
        }
        canvas->restore();
        return out;
      }
    }
  }

  // 3. Fallback to cached SkTypeface (handles platform color tables such as Apple sbix / CBDT).
  return rasterize_via_sk_typeface_fallback(request);
}

void clear_colr_typeface_cache() noexcept {
  global_typeface_cache().clear();
}

namespace internal {

SkTypeface* get_or_ref_cached_sk_typeface(std::uint64_t face_cache_id,
                                          std::span<const std::uint8_t> font_bytes,
                                          std::uint32_t face_index,
                                          std::span<const ColrVarAxis> var_axes) {
  ColrGlyphRequest req;
  req.face_cache_id = face_cache_id;
  req.font_bytes = font_bytes;
  req.face_index = face_index;
  req.var_axes = var_axes;
  sk_sp<SkTypeface> tf = global_typeface_cache().get_or_create(req);
  return tf.release();
}

}  // namespace internal
}  // namespace yacut::vector
