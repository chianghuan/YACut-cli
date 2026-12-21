// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 阶段 2 Post-ODT 字幕叠加光栅化器与草稿样式桥接（docs/subtitle_and_font_design.md §7–§9, §11）。
//
// 职责：
// 1. 提供 draft::TextStyleParams / TextSpan / TextAnimator / DraftSubtitleWord -> yacut::text
//    的单一事实源转换与缓存键哈希，供 TextRenderOp、SubtitleOverlayRenderer 与 BoundsIndex 共用；
// 2. 持有独立隔离的 TextLayoutCache / GlyphBitmapCache / TextRasterCache（简单 std::mutex，
//    绝不持锁执行排版/光栅化/文件 IO）；
// 3. 按 pts 与可选 track_ids 筛选活跃字幕 Cue，计算目标分辨率九宫格安全区物理矩形并产出
//    Straight-Alpha sRGB8+A 的 hal::SubtitleOverlayDesc（保活底层像素缓冲）。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/runtime/bounded_lru_cache.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/text/subtitle_types.hpp"
#include "yacut/text/text_animator.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/text/text_rasterizer.hpp"

namespace yacut::editor {

// ---- 共享文本排版 LRU 缓存（简单 std::mutex，按 OpContext / Renderer 隔离） ----

class TextLayoutCache {
 public:
  explicit TextLayoutCache(std::size_t max_entries = 256U,
                           std::size_t max_bytes = 8ULL * 1024ULL * 1024ULL)
      : lru_(max_entries, max_bytes) {}

  std::shared_ptr<const text::CachedTextLayout> find(std::uint64_t key) {
    std::lock_guard<std::mutex> lock(mu_);
    auto* hit = lru_.find(key);
    return hit != nullptr ? *hit : nullptr;
  }

  void put(std::uint64_t key, std::shared_ptr<const text::CachedTextLayout> layout) {
    if (!layout) {
      return;
    }
    const std::size_t approx_bytes =
        sizeof(text::CachedTextLayout) + layout->codepoints.size() * sizeof(char32_t) +
        layout->glyphs.size() * sizeof(text::ShapedGlyph) +
        layout->graphemes.size() * sizeof(text::GraphemeUnit) +
        layout->lines.size() * sizeof(text::LayoutLine);
    std::vector<std::shared_ptr<const text::CachedTextLayout>> evicted;
    std::lock_guard<std::mutex> lock(mu_);
    lru_.put(key, std::move(layout), approx_bytes, evicted);
  }

  void clear() {
    std::vector<std::shared_ptr<const text::CachedTextLayout>> evicted;
    std::lock_guard<std::mutex> lock(mu_);
    lru_.clear(evicted);
  }

 private:
  mutable std::mutex mu_;
  core::BoundedLruCache<std::uint64_t, std::shared_ptr<const text::CachedTextLayout>> lru_;
};

// ---- Draft <-> yacut::text 单一事实源桥接辅助 ---------------------------------

text::RgbaColor parse_draft_hex_color(std::string_view hex, text::RgbaColor fallback) noexcept;

text::TextLayoutStyle to_text_layout_style(const draft::TextStyleParams& style, double local_ms,
                                           float max_width_px, float max_height_px,
                                           std::string_view language = "en");

std::vector<text::TextSpanOverride> to_text_span_overrides(
    const std::vector<draft::TextSpan>& spans,
    const std::vector<core::SpanEffectOutlet>* outlets = nullptr);

std::vector<text::TextAnimatorSpec> to_text_animator_specs(
    const std::vector<draft::TextAnimator>& animators, std::uint64_t clip_seed);

std::vector<text::TimedWordRange> to_timed_word_ranges(
    const std::vector<draft::DraftSubtitleWord>& words, std::u32string_view codepoints);

std::uint64_t hash_text_layout_key(std::uint64_t snapshot_gen, std::string_view text,
                                   const text::TextLayoutStyle& style,
                                   const std::vector<text::TextSpanOverride>& spans) noexcept;

std::uint64_t hash_text_raster_key(std::uint64_t layout_key, float raster_scale,
                                   text::TextPixelFormat fmt, std::uint8_t port_tag,
                                   const text::AnimBoundsPadding& pad,
                                   std::int32_t max_tex_dim) noexcept;

// ---- Post-ODT CPU BGRA8 叠加辅助（供 !same_size resample 后与纯 CPU 路径复用） ---

void composite_subtitle_overlay_bgra_cpu(std::uint8_t* dst_bgra, std::uint32_t width,
                                         std::uint32_t height, std::size_t stride,
                                         const hal::SubtitleOverlayDesc& overlay,
                                         const hal::ColorInfo& output_color,
                                         bool preserve_alpha = false) noexcept;

// ---- 阶段 2 字幕叠加渲染器 ----------------------------------------------------

struct RenderedSubtitleOverlay {
  hal::SubtitleOverlayDesc desc{};
  std::shared_ptr<const text::RasterizedTextImage> image;

  bool valid() const noexcept { return image != nullptr && desc.valid(); }
};

class SubtitleOverlayRenderer {
 public:
  explicit SubtitleOverlayRenderer(EditorRuntime& runtime);

  // 评估 pts 时刻的活跃字幕轨并产出目标分辨率下的 Post-ODT SubtitleOverlayDesc。
  // track_ids 为空表示全部字幕轨；非空时仅叠加指定轨道。无活跃字幕返回 std::nullopt。
  std::optional<RenderedSubtitleOverlay> render_at(
      std::chrono::nanoseconds pts, std::uint32_t target_width, std::uint32_t target_height,
      const std::vector<std::string>& track_ids = {}) const;

  // 快速检查当前快照在 pts 时刻是否存在活跃字幕（无光栅化开销，供 PreviewSink 空帧判断）。
  bool has_active_subtitle(std::chrono::nanoseconds pts,
                           const std::vector<std::string>& track_ids = {}) const;

  void clear_caches();

 private:
  std::shared_ptr<const text::SubtitleDocument> load_external_doc(const std::string& path) const;

  EditorRuntime& runtime_;
  mutable TextLayoutCache layout_cache_;
  mutable text::GlyphBitmapCache glyph_cache_;
  mutable text::TextRasterCache raster_cache_;
  mutable std::mutex external_docs_mutex_;
  mutable std::unordered_map<std::string, std::shared_ptr<const text::SubtitleDocument>>
      external_docs_;
};

}  // namespace yacut::editor
