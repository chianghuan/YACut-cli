// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 4-Pass CPU 文本光栅化器与两级字节加权 LRU 缓存（零第三方头文件依赖）。
//
// 契约（§2.3 / §7.2 / §8.4 / §9.3 / §11.2）：
// 1. ThreadLocalFreeTypeContext RAII（FT_LOAD_NO_HINTING，持有 shared_ptr<const FontBuffer>，
//    析构时先 FT_Done_Face 再 FT_Done_FreeType）；
// 2. 4-Pass 分层合成：Pass 1 底板/per_line/BiDi 胶囊 -> Pass 2 脏包围盒阴影 ->
//    Pass 3 FT_STROKER_LINEJOIN_ROUND/LINECAP_ROUND 外描边 -> Pass 4 填充 + COLRv0/v1 (ThorVG) + 装饰线；
// 3. 内部预乘合成后在输出端单次解预乘为 Straight-Alpha RGBA8 / BGRA8；
// 4. GlyphBitmapCache（√2 Mip 分桶 + 1/4px 子像素分桶）与 TextRasterCache 均采用简单 std::mutex，
//    绝不持锁执行光栅化。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "yacut/core/runtime/bounded_lru_cache.hpp"
#include "yacut/export.hpp"
#include "yacut/text/text_animator.hpp"
#include "yacut/text/text_layout.hpp"

namespace yacut::text {

enum class TextPixelFormat : std::uint8_t {
  straight_rgba8 = 0,
  straight_bgra8 = 1,
};

struct GlyphBitmapKey {
  std::uint64_t face_cache_id = 0;
  std::uint64_t var_axes_hash = 0;
  std::uint32_t glyph_id = 0;
  std::uint16_t quantized_px = 0;         // 像素字号（或 √2 Mip 桶）
  std::uint16_t quantized_stroke_px = 0;  // 0 = 填充，>0 = 外描边半径 * 4
  std::uint8_t subpixel_bin_x = 0;        // 0..3 (1/4 px)
  bool is_color = false;

  bool operator==(const GlyphBitmapKey&) const noexcept = default;
};

struct GlyphBitmapKeyHash {
  std::size_t operator()(const GlyphBitmapKey& k) const noexcept;
};

struct GlyphBitmap {
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::int32_t bearing_x = 0;
  std::int32_t bearing_y = 0;
  bool is_color_rgba = false;  // false: 1bpp alpha8; true: 4bpp premultiplied RGBA8
  std::vector<std::uint8_t> pixels;
};

// 线程安全单字形字节加权 LRU 缓存（默认桌面 48 MiB）。
class YACUT_API GlyphBitmapCache {
 public:
  explicit GlyphBitmapCache(std::size_t max_bytes = 48ULL * 1024ULL * 1024ULL,
                            std::size_t max_entries = 16384U);

  std::shared_ptr<const GlyphBitmap> find(const GlyphBitmapKey& key);
  void put(const GlyphBitmapKey& key, std::shared_ptr<const GlyphBitmap> bitmap);
  void clear();

  std::size_t entry_count() const;
  std::size_t byte_usage() const;

 private:
  mutable std::mutex mu_;
  core::BoundedLruCache<GlyphBitmapKey, std::shared_ptr<const GlyphBitmap>, GlyphBitmapKeyHash> lru_;
};

struct RasterizedTextImage {
  std::int32_t width = 0;
  std::int32_t height = 0;
  TextPixelFormat format = TextPixelFormat::straight_rgba8;
  // 紧凑逻辑文本区在输出纹理内的物理像素偏移（用于锚点补偿与 content_rect）。
  std::int32_t content_offset_x = 0;
  std::int32_t content_offset_y = 0;
  std::int32_t content_width = 0;
  std::int32_t content_height = 0;
  std::vector<std::uint8_t> pixels;  // Straight-Alpha RGBA8 或 BGRA8
};

// 线程安全整句成品贴纸字节加权 LRU 缓存（默认桌面 96 MiB）。
class YACUT_API TextRasterCache {
 public:
  explicit TextRasterCache(std::size_t max_bytes = 96ULL * 1024ULL * 1024ULL,
                           std::size_t max_entries = 512U);

  std::shared_ptr<const RasterizedTextImage> find(std::uint64_t key);
  void put(std::uint64_t key, std::shared_ptr<const RasterizedTextImage> image);
  void clear();

  std::size_t entry_count() const;
  std::size_t byte_usage() const;

 private:
  mutable std::mutex mu_;
  core::BoundedLruCache<std::uint64_t, std::shared_ptr<const RasterizedTextImage>> lru_;
};

struct TextRasterOptions {
  float raster_scale = 1.0F;
  TextPixelFormat pixel_format = TextPixelFormat::straight_rgba8;
  bool dynamic_font_size = false;  // 开启 √2 Mip 分桶
  std::optional<std::uint8_t> filter_effect_port;  // 仅绘制指定互斥桶（Multi-Outlet）
  AnimBoundsPadding extra_padding{};               // 逻辑像素额外外扩（anim_padding / effect）
  std::int32_t max_texture_dim = 4096;
};

// 计算动态字号 √2 Mip 分桶（钳位至 [8, 512]）。
YACUT_API std::uint16_t quantize_sqrt2_mip_px(float req_px) noexcept;

// 执行 4-Pass CPU 光栅化（绝不持缓存锁执行 FreeType/ThorVG）。
YACUT_API RasterizedTextImage rasterize_text(const CachedTextLayout& layout,
                                             const TextLayoutStyle& style,
                                             const TextRasterOptions& opts,
                                             const EvaluatedTextAnimation* anim = nullptr,
                                             GlyphBitmapCache* glyph_cache = nullptr);

}  // namespace yacut::text
