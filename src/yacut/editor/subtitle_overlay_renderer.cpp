// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/subtitle_overlay_renderer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iterator>
#include <unordered_set>
#include <utility>

#include "yacut/core/color_math.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/core/platform_profile.hpp"
#include "yacut/text/subtitle_codec.hpp"

namespace yacut::editor {
namespace {

std::size_t default_glyph_cache_bytes() noexcept {
  return core::memory_profile() == core::MemoryProfile::desktop ? (48ULL * 1024ULL * 1024ULL)
                                                                : (12ULL * 1024ULL * 1024ULL);
}

std::size_t default_raster_cache_bytes() noexcept {
  return core::memory_profile() == core::MemoryProfile::desktop ? (96ULL * 1024ULL * 1024ULL)
                                                                : (24ULL * 1024ULL * 1024ULL);
}

struct ActiveCueEntry {
  std::string text;
  draft::TextStyleParams style{};
  draft::SubtitlePositionParams position{};
  std::vector<draft::TextSpan> spans;
  std::vector<draft::DraftSubtitleWord> words;
  std::string language;
  double local_ms = 0.0;
  double duration_ms = 1000.0;
  std::uint64_t seed = 0;
};

void compute_anchor_position(draft::SubtitleAnchorPreset preset, std::uint32_t target_w,
                             std::uint32_t target_h, std::int32_t img_w, std::int32_t img_h,
                             const draft::SubtitlePositionParams& pos, std::int32_t& out_x,
                             std::int32_t& out_y) noexcept {
  const double tw = static_cast<double>(target_w);
  const double th = static_cast<double>(target_h);
  const double iw = static_cast<double>(img_w);
  const double ih = static_cast<double>(img_h);
  const double mx = tw * std::clamp(pos.margin_x, 0.0, 0.45);
  const double my = th * std::clamp(pos.margin_y, 0.0, 0.45);
  const double ox = tw * pos.offset_x;
  const double oy = th * pos.offset_y;

  double x = (tw - iw) * 0.5 + ox;
  switch (preset) {
    case draft::SubtitleAnchorPreset::bottom_left:
    case draft::SubtitleAnchorPreset::top_left:
    case draft::SubtitleAnchorPreset::middle_left:
      x = mx + ox;
      break;
    case draft::SubtitleAnchorPreset::bottom_right:
    case draft::SubtitleAnchorPreset::top_right:
    case draft::SubtitleAnchorPreset::middle_right:
      x = tw - mx - iw + ox;
      break;
    default:
      break;
  }

  double y = th - my - ih + oy;
  switch (preset) {
    case draft::SubtitleAnchorPreset::top_left:
    case draft::SubtitleAnchorPreset::top_center:
    case draft::SubtitleAnchorPreset::top_right:
      y = my + oy;
      break;
    case draft::SubtitleAnchorPreset::middle_left:
    case draft::SubtitleAnchorPreset::middle_center:
    case draft::SubtitleAnchorPreset::middle_right:
      y = (th - ih) * 0.5 + oy;
      break;
    default:
      break;
  }

  out_x = static_cast<std::int32_t>(std::lround(x));
  out_y = static_cast<std::int32_t>(std::lround(y));
}

template <typename LoaderFn>
std::vector<ActiveCueEntry> collect_active_cues(const TextRuntimeSnapshot& snap,
                                                std::chrono::nanoseconds pts,
                                                const std::vector<std::string>& track_ids,
                                                const LoaderFn& load_external_doc,
                                                bool stop_at_first) {
  std::vector<ActiveCueEntry> active;
  const std::unordered_set<std::string_view> filter(track_ids.begin(), track_ids.end());
  for (const SubtitleTrackRuntimeData& tr : snap.subtitle_tracks) {
    if (!filter.empty() && filter.count(tr.track_id) == 0U) {
      continue;
    }
    for (const TextClipRuntimeData& c : tr.inline_clips) {
      if (pts >= c.timeline_start && pts < c.timeline_end && !c.style.text.empty()) {
        ActiveCueEntry entry;
        entry.text = c.style.text;
        entry.style = c.style;
        entry.position = tr.position;
        entry.spans = c.spans;
        entry.words = c.words;
        entry.language = tr.language;
        entry.local_ms = static_cast<double>((pts - c.timeline_start).count()) / 1'000'000.0;
        entry.duration_ms =
            static_cast<double>((c.timeline_end - c.timeline_start).count()) / 1'000'000.0;
        entry.seed = static_cast<std::uint64_t>(c.clip_id);
        active.push_back(std::move(entry));
        if (stop_at_first) {
          return active;
        }
      }
    }
    if (!tr.asset_path.empty()) {
      if (const auto doc = load_external_doc(tr.asset_path)) {
        const auto offset = std::chrono::milliseconds(tr.offset_ms - tr.source_in_ms);
        for (const text::SubtitleCue& cue : doc->cues) {
          const auto s = cue.start + offset;
          const auto e = cue.end + offset;
          if (pts >= s && pts < e && !cue.text.empty()) {
            ActiveCueEntry entry;
            entry.text = cue.text;
            entry.style = tr.track_style;
            entry.style.text = cue.text;
            entry.position = tr.position;
            entry.language = tr.language;
            entry.local_ms = static_cast<double>((pts - s).count()) / 1'000'000.0;
            entry.duration_ms = static_cast<double>((e - s).count()) / 1'000'000.0;
            active.push_back(std::move(entry));
            if (stop_at_first) {
              return active;
            }
          }
        }
      }
    }
  }
  return active;
}

}  // namespace

void composite_subtitle_overlay_bgra_cpu(std::uint8_t* dst_bgra, std::uint32_t width,
                                         std::uint32_t height, std::size_t stride,
                                         const hal::SubtitleOverlayDesc& overlay,
                                         const hal::ColorInfo& output_color,
                                         bool preserve_alpha) noexcept {
  hal::blend_subtitle_overlay_cpu(dst_bgra, width, height, stride, hal::PixelFormat::bgra8,
                                  overlay, output_color, preserve_alpha);
}

SubtitleOverlayRenderer::SubtitleOverlayRenderer(EditorRuntime& runtime)
    : runtime_(runtime),
      glyph_cache_(default_glyph_cache_bytes()),
      raster_cache_(default_raster_cache_bytes()) {}

void SubtitleOverlayRenderer::clear_caches() {
  layout_cache_.clear();
  glyph_cache_.clear();
  raster_cache_.clear();
  std::lock_guard<std::mutex> lock(external_docs_mutex_);
  external_docs_.clear();
}

std::shared_ptr<const text::SubtitleDocument> SubtitleOverlayRenderer::load_external_doc(
    const std::string& path) const {
  if (path.empty()) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(external_docs_mutex_);
    if (const auto it = external_docs_.find(path); it != external_docs_.end()) {
      return it->second;
    }
  }
  std::ifstream in(core::utf8_to_path(path), std::ios::binary);
  std::shared_ptr<const text::SubtitleDocument> parsed_doc;
  if (in.is_open()) {
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (auto parsed = text::parse_subtitle(raw, text::SubtitleFormat::unknown, {}, path);
        parsed.has_value()) {
      parsed_doc = std::make_shared<text::SubtitleDocument>(std::move(parsed.value().document));
    }
  }
  std::lock_guard<std::mutex> lock(external_docs_mutex_);
  external_docs_.emplace(path, parsed_doc);
  return parsed_doc;
}

bool SubtitleOverlayRenderer::has_active_subtitle(
    std::chrono::nanoseconds pts, const std::vector<std::string>& track_ids) const {
  const auto snap = runtime_.text_snapshot.acquire();
  if (!snap || snap->subtitle_tracks.empty()) {
    return false;
  }
  const auto active = collect_active_cues(
      *snap, pts, track_ids, [this](const std::string& p) { return load_external_doc(p); },
      /*stop_at_first=*/true);
  return !active.empty();
}

std::optional<RenderedSubtitleOverlay> SubtitleOverlayRenderer::render_at(
    std::chrono::nanoseconds pts, std::uint32_t target_width, std::uint32_t target_height,
    const std::vector<std::string>& track_ids) const {
  if (target_width == 0U || target_height == 0U) {
    return std::nullopt;
  }
  const auto snap = runtime_.text_snapshot.acquire();
  if (!snap || snap->subtitle_tracks.empty()) {
    return std::nullopt;
  }

  std::vector<ActiveCueEntry> active = collect_active_cues(
      *snap, pts, track_ids, [this](const std::string& p) { return load_external_doc(p); },
      /*stop_at_first=*/false);
  if (active.empty()) {
    return std::nullopt;
  }

  // 若同帧多条字幕重叠，按行拼接为统一块（保持 9 宫格安全区定位与单次 Post-ODT 混合）。
  ActiveCueEntry& primary = active.front();
  if (active.size() > 1U) {
    for (std::size_t i = 1; i < active.size(); ++i) {
      primary.text.push_back('\n');
      primary.text.append(active[i].text);
    }
    primary.spans.clear();
    primary.words.clear();
  }

  const double logical_w = snap->logical_canvas_width > 0U
                               ? static_cast<double>(snap->logical_canvas_width)
                               : static_cast<double>(target_width);
  const double logical_h = snap->logical_canvas_height > 0U
                               ? static_cast<double>(snap->logical_canvas_height)
                               : static_cast<double>(target_height);
  const double raster_scale =
      std::min(static_cast<double>(target_width) / logical_w,
               static_cast<double>(target_height) / logical_h);
  const float max_w = static_cast<float>(
      std::max(1.0, logical_w * (1.0 - 2.0 * std::clamp(primary.position.margin_x, 0.0, 0.45))));
  const text::TextLayoutStyle layout_style =
      to_text_layout_style(primary.style, primary.local_ms, max_w, 0.0F, primary.language);
  const std::vector<text::TextSpanOverride> span_overrides =
      to_text_span_overrides(primary.spans);
  const std::uint64_t layout_key =
      hash_text_layout_key(snap->generation, primary.text, layout_style, span_overrides);

  std::shared_ptr<const text::CachedTextLayout> layout = layout_cache_.find(layout_key);
  if (!layout) {
    const text::FontRegistrySnapshot fonts =
        snap->fonts.valid() ? snap->fonts
                            : (runtime_.font_registry ? runtime_.font_registry->clone_snapshot()
                                                      : text::FontRegistrySnapshot{});
    layout = std::make_shared<text::CachedTextLayout>(
        text::layout_text(primary.text, layout_style, span_overrides, fonts));
    layout_cache_.put(layout_key, layout);
  }

  const bool has_anim = !primary.style.animators.empty() || !primary.words.empty();
  text::TextRasterOptions raster_opts;
  raster_opts.raster_scale = static_cast<float>(std::max(0.05, raster_scale));
  raster_opts.pixel_format = text::TextPixelFormat::straight_rgba8;
  raster_opts.dynamic_font_size = !primary.style.font_size.is_constant();
  raster_opts.max_texture_dim =
      static_cast<std::int32_t>(std::max<std::uint32_t>(target_width, target_height));

  std::shared_ptr<const text::RasterizedTextImage> image;
  std::uint64_t gen_key = 0;
  if (!has_anim) {
    gen_key = hash_text_raster_key(layout_key, raster_opts.raster_scale, raster_opts.pixel_format,
                                   0U, raster_opts.extra_padding, raster_opts.max_texture_dim);
    image = raster_cache_.find(gen_key);
    if (!image) {
      image = std::make_shared<text::RasterizedTextImage>(
          text::rasterize_text(*layout, layout_style, raster_opts, nullptr, &glyph_cache_));
      raster_cache_.put(gen_key, image);
    }
  } else {
    const auto anim_specs = to_text_animator_specs(primary.style.animators, primary.seed);
    const auto timed_words = to_timed_word_ranges(primary.words, layout->codepoints);
    raster_opts.extra_padding = text::compute_anim_padding(*layout, anim_specs);
    const text::EvaluatedTextAnimation evaluated = text::evaluate_text_animation(
        *layout, layout_style.align, anim_specs, timed_words, primary.local_ms,
        primary.duration_ms);
    image = std::make_shared<text::RasterizedTextImage>(
        text::rasterize_text(*layout, layout_style, raster_opts, &evaluated, &glyph_cache_));
    gen_key = layout_key ^ static_cast<std::uint64_t>(std::llround(primary.local_ms * 100.0));
    if (gen_key == 0ULL) {
      gen_key = 1ULL;
    }
  }

  if (!image || image->width <= 0 || image->height <= 0 || image->pixels.empty()) {
    return std::nullopt;
  }

  RenderedSubtitleOverlay out;
  out.image = std::move(image);
  out.desc.cpu_pixels = out.image->pixels.data();
  out.desc.src_width = static_cast<std::uint32_t>(out.image->width);
  out.desc.src_height = static_cast<std::uint32_t>(out.image->height);
  out.desc.src_stride = static_cast<std::size_t>(out.image->width) * 4U;
  out.desc.format = hal::PixelFormat::rgba8;
  compute_anchor_position(primary.position.anchor_preset, target_width, target_height,
                          out.image->width, out.image->height, primary.position, out.desc.dst_x,
                          out.desc.dst_y);
  out.desc.dst_width = out.desc.src_width;
  out.desc.dst_height = out.desc.src_height;
  out.desc.reference_white_nits =
      static_cast<float>(std::clamp(primary.style.reference_white_nits, 10.0, 10000.0));
  out.desc.generation = gen_key;
  return out;
}

}  // namespace yacut::editor
