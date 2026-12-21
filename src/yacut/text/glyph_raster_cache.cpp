// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/text/text_rasterizer.hpp"
#include "yacut/text/text_rasterizer_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>
#include <unordered_map>
#include <utility>

#include <ft2build.h>
#include FT_COLOR_H
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include FT_STROKER_H

#include <thorvg.h>

namespace yacut::text {
namespace {

constexpr std::size_t kThreadLocalFaceCacheCap = 32U;

void ensure_thorvg_ready() noexcept {
  struct Guard {
    Guard() { static_cast<void>(tvg::Initializer::init(0)); }
    ~Guard() { static_cast<void>(tvg::Initializer::term()); }
  };
  static const Guard kGuard;
  (void)kGuard;
}

class ThreadLocalFreeTypeContext {
 public:
  ThreadLocalFreeTypeContext() { FT_Init_FreeType(&lib_); }
  ~ThreadLocalFreeTypeContext() {
    for (auto& e : lru_) {
      if (e.face != nullptr) FT_Done_Face(e.face);
    }
    lru_.clear();
    index_.clear();
    if (lib_ != nullptr) {
      FT_Done_FreeType(lib_);
      lib_ = nullptr;
    }
  }
  ThreadLocalFreeTypeContext(const ThreadLocalFreeTypeContext&) = delete;
  ThreadLocalFreeTypeContext& operator=(const ThreadLocalFreeTypeContext&) = delete;

  FT_Library library() const noexcept { return lib_; }

  FT_Face get_face(const FontFaceHandle& handle) {
    if (lib_ == nullptr || !handle) return nullptr;
    const std::uint64_t key = handle.cache_key_id();
    if (const auto it = index_.find(key); it != index_.end()) {
      lru_.splice(lru_.begin(), lru_, it->second);
      return it->second->face;
    }
    auto buf = handle.buffer();
    if (!buf || buf->empty()) return nullptr;
    FT_Face face = nullptr;
    if (FT_New_Memory_Face(lib_, buf->data(), static_cast<FT_Long>(buf->size()),
                           static_cast<FT_Long>(handle.metadata().face_index), &face) != 0 ||
        face == nullptr) {
      return nullptr;
    }
    lru_.push_front(CachedFace{key, std::move(buf), face});
    index_.emplace(key, lru_.begin());
    while (lru_.size() > kThreadLocalFaceCacheCap) {
      auto& tail = lru_.back();
      if (tail.face != nullptr) FT_Done_Face(tail.face);
      index_.erase(tail.key);
      lru_.pop_back();
    }
    return face;
  }

 private:
  struct CachedFace {
    std::uint64_t key = 0;
    std::shared_ptr<const FontBuffer> buffer;
    FT_Face face = nullptr;
  };
  FT_Library lib_ = nullptr;
  std::list<CachedFace> lru_;
  std::unordered_map<std::uint64_t, std::list<CachedFace>::iterator> index_;
};

ThreadLocalFreeTypeContext& tl_ft() {
  thread_local ThreadLocalFreeTypeContext ctx;
  return ctx;
}

void apply_var_axes_ft(FT_Face face, const std::vector<VarAxisCoord>& axes) {
  if (axes.empty()) return;
  FT_MM_Var* mm_var = nullptr;
  if (FT_Get_MM_Var(face, &mm_var) != 0 || mm_var == nullptr) return;
  std::vector<FT_Fixed> coords(mm_var->num_axis);
  for (FT_UInt i = 0; i < mm_var->num_axis; ++i) {
    coords[i] = mm_var->axis[i].def;
    for (const auto& ax : axes) {
      if (mm_var->axis[i].tag == ax.tag) {
        coords[i] = static_cast<FT_Fixed>(std::lround(ax.value * 65536.0F));
        break;
      }
    }
  }
  FT_Set_Var_Design_Coordinates(face, mm_var->num_axis, coords.data());
  FT_Done_MM_Var(tl_ft().library(), mm_var);
}

std::shared_ptr<GlyphBitmap> rasterize_colr_thorvg(FT_Face face, std::uint32_t glyph_id,
                                                   int px_size) {
  FT_Palette_Data pal_data{};
  FT_Color* palette = nullptr;
  if (FT_Palette_Data_Get(face, &pal_data) != 0 || FT_Palette_Select(face, 0, &palette) != 0 ||
      palette == nullptr) {
    return nullptr;
  }

  FT_LayerIterator iter{};
  iter.p = nullptr;
  FT_UInt layer_gid = 0, layer_cidx = 0;
  const bool has_v0 = FT_Get_Color_Glyph_Layer(face, glyph_id, &layer_gid, &layer_cidx, &iter) != 0;
  FT_OpaquePaint opaque_paint{nullptr, 0};
  const bool has_v1 =
      !has_v0 && FT_Get_Color_Glyph_Paint(face, glyph_id, FT_COLOR_INCLUDE_ROOT_TRANSFORM,
                                          &opaque_paint) != 0;
  if (!has_v0 && !has_v1) return nullptr;

  ensure_thorvg_ready();
  const int dim = std::clamp(px_size + 4, 8, 512);
  std::vector<std::uint32_t> canvas_buf(static_cast<std::size_t>(dim * dim), 0U);
  auto* canvas = tvg::SwCanvas::gen();
  if (canvas == nullptr) return nullptr;
  canvas->target(canvas_buf.data(), static_cast<std::uint32_t>(dim),
                 static_cast<std::uint32_t>(dim), static_cast<std::uint32_t>(dim),
                 tvg::ColorSpace::ABGR8888);

  const float origin_x = 2.0F;
  const float origin_y = static_cast<float>(dim) * 0.82F;
  auto append_outline = [&](FT_UInt gid, RgbaColor c) {
    if (FT_Load_Glyph(face, gid, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0 ||
        face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
      return;
    }
    auto* shape = tvg::Shape::gen();
    const FT_Outline& ol = face->glyph->outline;
    int first = 0;
    for (int ci = 0; ci < ol.n_contours; ++ci) {
      const int last = ol.contours[ci];
      if (last < first) continue;
      shape->moveTo(origin_x + static_cast<float>(ol.points[first].x) / 64.0F,
                    origin_y - static_cast<float>(ol.points[first].y) / 64.0F);
      for (int i = first + 1; i <= last; ++i) {
        shape->lineTo(origin_x + static_cast<float>(ol.points[i].x) / 64.0F,
                      origin_y - static_cast<float>(ol.points[i].y) / 64.0F);
      }
      shape->close();
      first = last + 1;
    }
    shape->fill(c.r, c.g, c.b, c.a);
    canvas->add(shape);
  };

  if (has_v0) {
    iter.p = nullptr;
    while (FT_Get_Color_Glyph_Layer(face, glyph_id, &layer_gid, &layer_cidx, &iter) != 0) {
      RgbaColor c{255, 255, 255, 255};
      if (layer_cidx != 0xFFFFU && layer_cidx < pal_data.num_palette_entries) {
        const FT_Color& fc = palette[layer_cidx];
        c = RgbaColor{fc.red, fc.green, fc.blue, fc.alpha};
      }
      append_outline(layer_gid, c);
    }
  } else {
    FT_COLR_Paint paint{};
    if (FT_Get_Paint(face, opaque_paint, &paint) != 0 && paint.format == FT_COLR_PAINTFORMAT_GLYPH) {
      append_outline(paint.u.glyph.glyphID, RgbaColor{255, 255, 255, 255});
    }
  }

  canvas->update();
  canvas->draw(true);
  canvas->sync();
  delete canvas;

  auto bmp = std::make_shared<GlyphBitmap>();
  bmp->width = dim;
  bmp->height = dim;
  bmp->bearing_x = -2;
  bmp->bearing_y = static_cast<std::int32_t>(std::lround(origin_y));
  bmp->is_color_rgba = true;
  bmp->pixels.resize(static_cast<std::size_t>(dim * dim * 4));
  std::memcpy(bmp->pixels.data(), canvas_buf.data(), bmp->pixels.size());
  return bmp;
}

}  // namespace

namespace detail {

std::shared_ptr<const GlyphBitmap> rasterize_single_glyph(const ShapedGlyph& g,
                                                          std::uint16_t px_size,
                                                          std::uint16_t stroke_q4,
                                                          std::uint8_t subpixel_bin_x,
                                                          bool add_border_1px) {
  FT_Face face = tl_ft().get_face(g.face);
  if (face == nullptr) return nullptr;
  FT_Set_Pixel_Sizes(face, 0, px_size);
  apply_var_axes_ft(face, g.var_axes);

  if (g.face.metadata().has_color_table) {
    if (stroke_q4 > 0) return nullptr;
    if (auto colr = rasterize_colr_thorvg(face, g.glyph_id, px_size)) return colr;
  }

  if (FT_Load_Glyph(face, g.glyph_id, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0 ||
      face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
    return nullptr;
  }

  if (g.synthetic_bold) {
    FT_Outline_Embolden(&face->glyph->outline,
                        static_cast<FT_Pos>(std::max<int>(1, px_size / 24)) * 64);
  }
  if (g.synthetic_italic) {
    FT_Matrix shear{0x10000L, static_cast<FT_Fixed>(0.2125 * 65536.0), 0, 0x10000L};
    FT_Outline_Transform(&face->glyph->outline, &shear);
  }
  if (subpixel_bin_x > 0) {
    FT_Outline_Translate(&face->glyph->outline, static_cast<FT_Pos>(subpixel_bin_x) * 16, 0);
  }

  FT_Glyph glyph_obj = nullptr;
  if (FT_Get_Glyph(face->glyph, &glyph_obj) != 0 || glyph_obj == nullptr) return nullptr;

  if (stroke_q4 > 0) {
    FT_Stroker stroker = nullptr;
    if (FT_Stroker_New(tl_ft().library(), &stroker) == 0 && stroker != nullptr) {
      FT_Stroker_Set(stroker, static_cast<FT_Fixed>(stroke_q4) * 16, FT_STROKER_LINECAP_ROUND,
                     FT_STROKER_LINEJOIN_ROUND, 0);
      FT_Glyph_StrokeBorder(&glyph_obj, stroker, 0, 1);
      FT_Stroker_Done(stroker);
    }
  }

  if (FT_Glyph_To_Bitmap(&glyph_obj, FT_RENDER_MODE_NORMAL, nullptr, 1) != 0) {
    FT_Done_Glyph(glyph_obj);
    return nullptr;
  }

  const auto* bm_glyph = reinterpret_cast<FT_BitmapGlyph>(glyph_obj);
  const FT_Bitmap& ft_bm = bm_glyph->bitmap;
  const int pad = add_border_1px ? 1 : 0;
  auto out = std::make_shared<GlyphBitmap>();
  out->width = static_cast<std::int32_t>(ft_bm.width) + pad * 2;
  out->height = static_cast<std::int32_t>(ft_bm.rows) + pad * 2;
  out->bearing_x = bm_glyph->left - pad;
  out->bearing_y = bm_glyph->top + pad;
  out->is_color_rgba = false;
  out->pixels.assign(static_cast<std::size_t>(std::max(0, out->width * out->height)), 0U);

  for (unsigned int r = 0; r < ft_bm.rows; ++r) {
    const std::uint8_t* src =
        ft_bm.buffer + static_cast<std::size_t>(r) * static_cast<std::size_t>(std::abs(ft_bm.pitch));
    std::uint8_t* dst = out->pixels.data() +
                        static_cast<std::size_t>(static_cast<int>(r) + pad) *
                            static_cast<std::size_t>(out->width) +
                        static_cast<std::size_t>(pad);
    std::memcpy(dst, src, ft_bm.width);
  }
  FT_Done_Glyph(glyph_obj);
  return out;
}

}  // namespace detail

std::size_t GlyphBitmapKeyHash::operator()(const GlyphBitmapKey& k) const noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  auto mix = [&](std::uint64_t v) { h = (h ^ v) * 1099511628211ULL; };
  mix(k.face_cache_id);
  mix(k.var_axes_hash);
  mix(k.glyph_id);
  mix((static_cast<std::uint64_t>(k.quantized_px) << 24U) |
      (static_cast<std::uint64_t>(k.quantized_stroke_px) << 8U) |
      (static_cast<std::uint64_t>(k.subpixel_bin_x) << 1U) | (k.is_color ? 1U : 0U));
  return static_cast<std::size_t>(h);
}

GlyphBitmapCache::GlyphBitmapCache(std::size_t max_bytes, std::size_t max_entries)
    : lru_(max_entries, max_bytes) {}

std::shared_ptr<const GlyphBitmap> GlyphBitmapCache::find(const GlyphBitmapKey& key) {
  std::lock_guard<std::mutex> lock(mu_);
  auto* ptr = lru_.find(key);
  return ptr != nullptr ? *ptr : nullptr;
}

void GlyphBitmapCache::put(const GlyphBitmapKey& key, std::shared_ptr<const GlyphBitmap> bitmap) {
  if (!bitmap) return;
  const std::size_t bytes = bitmap->pixels.size() + sizeof(GlyphBitmap) + 64U;
  std::vector<std::shared_ptr<const GlyphBitmap>> evicted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    lru_.put(key, std::move(bitmap), bytes, evicted);
  }
}

void GlyphBitmapCache::clear() {
  std::vector<std::shared_ptr<const GlyphBitmap>> evicted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    lru_.clear(evicted);
  }
}

std::size_t GlyphBitmapCache::entry_count() const {
  std::lock_guard<std::mutex> lock(mu_);
  return lru_.size();
}

std::size_t GlyphBitmapCache::byte_usage() const {
  std::lock_guard<std::mutex> lock(mu_);
  return lru_.bytes();
}

TextRasterCache::TextRasterCache(std::size_t max_bytes, std::size_t max_entries)
    : lru_(max_entries, max_bytes) {}

std::shared_ptr<const RasterizedTextImage> TextRasterCache::find(std::uint64_t key) {
  std::lock_guard<std::mutex> lock(mu_);
  auto* ptr = lru_.find(key);
  return ptr != nullptr ? *ptr : nullptr;
}

void TextRasterCache::put(std::uint64_t key, std::shared_ptr<const RasterizedTextImage> image) {
  if (!image) return;
  const std::size_t bytes = image->pixels.size() + sizeof(RasterizedTextImage) + 64U;
  std::vector<std::shared_ptr<const RasterizedTextImage>> evicted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    lru_.put(key, std::move(image), bytes, evicted);
  }
}

void TextRasterCache::clear() {
  std::vector<std::shared_ptr<const RasterizedTextImage>> evicted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    lru_.clear(evicted);
  }
}

std::size_t TextRasterCache::entry_count() const {
  std::lock_guard<std::mutex> lock(mu_);
  return lru_.size();
}

std::size_t TextRasterCache::byte_usage() const {
  std::lock_guard<std::mutex> lock(mu_);
  return lru_.bytes();
}

std::uint16_t quantize_sqrt2_mip_px(float req_px) noexcept {
  const float clamped = std::clamp(req_px, 8.0F, 512.0F);
  const float log_s2 = 0.5F * std::log(2.0F);
  const float bucket = std::pow(2.0F, 0.5F * std::ceil(std::log(clamped) / log_s2));
  return static_cast<std::uint16_t>(std::clamp<int>(static_cast<int>(std::lround(bucket)), 8, 512));
}

}  // namespace yacut::text
