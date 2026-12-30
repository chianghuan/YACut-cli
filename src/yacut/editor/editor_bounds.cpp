// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// YACutEditor 几何包围盒与画布点击拾取实现（与主流程 editor.cpp 物理分离）：
//
// 线程安全模型：
// - BoundsIndex 持有不可变 shared_ptr<const BoundsSnapshot>，在 load()/clone() 完成时原子替换；
// - 查询路径仅做极短锁 acquire 拿到 BoundsSnapshot 与 EffectParamsVersion::Snapshot，随后全程
//   无锁纯 CPU 计算（复用 core::compute_layer_bounds / core::point_in_obb）；
// - 素材展示尺寸（display_width / display_height）按路径惰性探测并缓存，load() 零额外 IO。

#include "yacut/editor/editor.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/layer_geometry.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/subtitle_overlay_renderer.hpp"
#include "yacut/text/text_layout.hpp"
#include "yacut/vector/lottie_animation.hpp"
#include "yacut/vector/svg_document.hpp"

namespace yacut::editor {

namespace {

struct VideoClipEntry {
  std::string track_id;
  std::string clip_id;
  core::TrackId runtime_track_id = 0;
  core::ClipId runtime_clip_id = 0;
  std::uint32_t layer = 0;
  core::Timestamp timeline_start{0};
  core::Timestamp timeline_end{0};
  std::string asset_path;
  bool offline = false;
  bool is_text = false;
  bool is_generator = false;
  core::LayerSizingMode default_sizing_mode = core::LayerSizingMode::fit_canvas;
  std::uint32_t intrinsic_width = 0;
  std::uint32_t intrinsic_height = 0;
};

struct BoundsSnapshot {
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  // 按渲染叠放逆序排列（layer 降序、runtime_track_id 降序、runtime_clip_id 降序），
  // 下标 0 即最顶层可见图层，hit_test / query_layer_bounds 无需查询期重排。
  std::vector<VideoClipEntry> clips;
  // "track_id/clip_id" -> clips 下标
  std::unordered_map<std::string, std::size_t> by_scoped_key;
  // 全局唯一 clip_id -> clips 下标（跨轨重名的 clip_id 不放入此表）
  std::unordered_map<std::string, std::size_t> by_unique_clip_id;
};

}  // namespace

struct BoundsIndex {
  mutable std::mutex snapshot_mutex;
  std::shared_ptr<const BoundsSnapshot> snapshot;

  mutable std::mutex dims_mutex;
  // path -> (display_width, display_height)；(0, 0) 表示探测失败（查询期回落画布尺寸）。
  mutable std::unordered_map<std::string, std::pair<std::uint32_t, std::uint32_t>> dims_cache;

  std::shared_ptr<const BoundsSnapshot> acquire_snapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    return snapshot;
  }

  void publish_snapshot(std::shared_ptr<const BoundsSnapshot> next) {
    std::lock_guard<std::mutex> lock(snapshot_mutex);
    snapshot = std::move(next);
  }

  std::pair<std::uint32_t, std::uint32_t> resolve_dimensions(const std::string& path,
                                                             std::uint32_t fallback_w,
                                                             std::uint32_t fallback_h) const {
    if (path.empty()) {
      return {fallback_w, fallback_h};
    }
    {
      std::lock_guard<std::mutex> lock(dims_mutex);
      if (const auto it = dims_cache.find(path); it != dims_cache.end()) {
        const auto [w, h] = it->second;
        return (w > 0U && h > 0U) ? std::make_pair(w, h) : std::make_pair(fallback_w, fallback_h);
      }
    }

    // 锁外执行一次性轻量媒体头探测，避免阻塞其他查询线程。
    std::uint32_t probed_w = 0U;
    std::uint32_t probed_h = 0U;
    if (const auto probed = probe_media(path); probed.has_value()) {
      const MediaProbe& info = probed.value();
      if (info.video.has_value() && info.video->display_width > 0U &&
          info.video->display_height > 0U) {
        probed_w = info.video->display_width;
        probed_h = info.video->display_height;
      } else if (info.width > 0U && info.height > 0U) {
        probed_w = info.width;
        probed_h = info.height;
      }
    }

    {
      std::lock_guard<std::mutex> lock(dims_mutex);
      dims_cache.emplace(path, std::make_pair(probed_w, probed_h));
    }
    return (probed_w > 0U && probed_h > 0U) ? std::make_pair(probed_w, probed_h)
                                            : std::make_pair(fallback_w, fallback_h);
  }
};

namespace {

std::string to_lower_ext(const std::filesystem::path& p) {
  std::string ext = p.extension().string();
  for (char& c : ext) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return ext;
}

std::pair<std::uint32_t, std::uint32_t> resolve_generator_intrinsic_size(
    const EditorContent& content, const EditorRuntime* runtime, core::AssetId asset_id,
    const std::string& asset_path) {
  if (!asset_path.empty()) {
    const std::filesystem::path fs_path(asset_path);
    std::error_code ec;
    if (std::filesystem::is_regular_file(fs_path, ec) && !ec) {
      const std::string ext = to_lower_ext(fs_path);
      if (ext == ".svg") {
        if (auto doc = vector::SvgDocument::load_file(asset_path);
            doc && doc.value().valid() && doc.value().intrinsic_width() > 0.0F &&
            doc.value().intrinsic_height() > 0.0F) {
          return {static_cast<std::uint32_t>(std::max<long>(1L, std::lround(doc.value().intrinsic_width()))),
                  static_cast<std::uint32_t>(std::max<long>(1L, std::lround(doc.value().intrinsic_height())))};
        }
      } else if (ext == ".lot" || ext == ".lottie" || ext == ".json") {
        if (auto anim = vector::LottieAnimation::load_file(asset_path);
            anim && anim.value().valid() && anim.value().width() > 0.0F &&
            anim.value().height() > 0.0F) {
          return {static_cast<std::uint32_t>(std::max<long>(1L, std::lround(anim.value().width()))),
                  static_cast<std::uint32_t>(std::max<long>(1L, std::lround(anim.value().height())))};
        }
      }
    }
  }
  if (runtime != nullptr && runtime->effect_packages != nullptr) {
    std::shared_ptr<const effect::EffectPackage> pkg;
    if (const auto bit = content.effect_package_bindings.find(asset_id);
        bit != content.effect_package_bindings.end()) {
      pkg = runtime->effect_packages->find_by_id(bit->second.ref);
      if (!pkg && !bit->second.is_logical_id && !bit->second.ref.empty()) {
        if (auto loaded = runtime->effect_packages->load_from_path(bit->second.ref)) {
          pkg = std::move(loaded.value());
        }
      }
    } else if (!asset_path.empty()) {
      if (auto loaded = runtime->effect_packages->load_from_path(asset_path)) {
        pkg = std::move(loaded.value());
      }
    }
    if (pkg && pkg->manifest.view_box.has_value() && pkg->manifest.view_box->valid()) {
      return {pkg->manifest.view_box->width, pkg->manifest.view_box->height};
    }
  }
  return {0U, 0U};
}

std::optional<ClipBounds> evaluate_entry(const BoundsIndex& index, const BoundsSnapshot& snap,
                                         const VideoClipEntry& entry, core::Timestamp pts,
                                         const core::EffectParams* params,
                                         const EditorRuntime& runtime) {
  const double local_ms =
      static_cast<double>((pts - entry.timeline_start).count()) / 1'000'000.0;
  core::EvaluatedLayerParams lp{};
  if (params != nullptr) {
    if (const std::optional<core::EvaluatedLayerParams> evaluated =
            params->eval_layer(entry.runtime_track_id, entry.runtime_clip_id, local_ms);
        evaluated.has_value()) {
      lp = *evaluated;
    }
  }

  std::uint32_t src_w = snap.canvas_width;
  std::uint32_t src_h = snap.canvas_height;
  core::LayerGeometryOptions geom_opts{};

  if (entry.is_text) {
    const auto text_snap = runtime.text_snapshot.acquire();
    if (!text_snap) {
      return std::nullopt;
    }
    const auto it = text_snap->text_clips.find(entry.runtime_clip_id);
    if (it == text_snap->text_clips.end() || it->second.style.text.empty()) {
      return std::nullopt;
    }
    const TextClipRuntimeData& clip_data = it->second;
    const text::FontRegistrySnapshot fonts =
        text_snap->fonts.valid() ? text_snap->fonts
                                 : (runtime.font_registry ? runtime.font_registry->clone_snapshot()
                                                          : text::FontRegistrySnapshot{});
    // 零 UI 线程磁盘 IO 红线：显式绑定的字体仍在后台预加载时返回 not_ready（nullopt）。
    if (!clip_data.style.font_asset_id.empty() &&
        !fonts.try_get_loaded(clip_data.style.font_asset_id).has_value()) {
      return std::nullopt;
    }
    const float max_w = clip_data.style.box_width > 0.0
                            ? static_cast<float>(clip_data.style.box_width * snap.canvas_width)
                            : 0.0F;
    const float max_h = clip_data.style.box_height > 0.0
                            ? static_cast<float>(clip_data.style.box_height * snap.canvas_height)
                            : 0.0F;
    const text::TextLayoutStyle layout_style =
        to_text_layout_style(clip_data.style, local_ms, max_w, max_h);
    const auto span_overrides = to_text_span_overrides(clip_data.spans);
    const text::TextBounds measured =
        text::measure_text_bounds(clip_data.style.text, layout_style, span_overrides, fonts);
    if (measured.width <= 0.0F || measured.height <= 0.0F) {
      return std::nullopt;
    }
    src_w = static_cast<std::uint32_t>(std::max<long>(1L, std::lround(measured.width)));
    src_h = static_cast<std::uint32_t>(std::max<long>(1L, std::lround(measured.height)));
    geom_opts.sizing_mode = lp.sizing_mode.value_or(core::LayerSizingMode::native_size);
  } else if (entry.is_generator) {
    const core::LayerSizingMode eff_sizing = lp.sizing_mode.value_or(entry.default_sizing_mode);
    geom_opts.sizing_mode = eff_sizing;
    if (eff_sizing == core::LayerSizingMode::native_size && entry.intrinsic_width > 0U &&
        entry.intrinsic_height > 0U) {
      src_w = entry.intrinsic_width;
      src_h = entry.intrinsic_height;
    } else {
      src_w = snap.canvas_width;
      src_h = snap.canvas_height;
    }
  } else {
    std::tie(src_w, src_h) =
        index.resolve_dimensions(entry.asset_path, snap.canvas_width, snap.canvas_height);
  }

  ClipBounds out;
  out.track_id = entry.track_id;
  out.clip_id = entry.clip_id;
  out.runtime_track_id = entry.runtime_track_id;
  out.runtime_clip_id = entry.runtime_clip_id;
  out.layer = entry.layer;
  out.bounds = core::compute_layer_bounds(src_w, src_h, snap.canvas_width, snap.canvas_height,
                                          lp.transform, lp.crop, geom_opts);
  return out;
}

bool clip_active_at(const VideoClipEntry& entry, core::Timestamp pts) noexcept {
  return !entry.offline && pts >= entry.timeline_start && pts < entry.timeline_end;
}

}  // namespace

std::shared_ptr<BoundsIndex> YACutEditor::make_bounds_index() {
  return std::make_shared<BoundsIndex>();
}

void YACutEditor::publish_bounds_snapshot() {
  if (!bounds_index_) {
    return;
  }
  if (!loaded_ || !document_.topology) {
    bounds_index_->publish_snapshot(nullptr);
    return;
  }

  auto next = std::make_shared<BoundsSnapshot>();
  next->canvas_width = content_.canvas_width;
  next->canvas_height = content_.canvas_height;

  // 建立运行时 (track, clip) -> Clip 查表以精确对齐离线标记与时间窗口。
  std::unordered_map<std::uint64_t, const core::Clip*> runtime_clips;
  const auto make_rt_key = [](core::TrackId t, core::ClipId c) noexcept {
    return (static_cast<std::uint64_t>(t) << 32U) | static_cast<std::uint64_t>(c);
  };
  for (const core::Clip& clip : content_.timeline.clips()) {
    runtime_clips.emplace(make_rt_key(clip.track, clip.id), &clip);
  }

  for (const draft::DraftTrack& track : document_.topology->tracks) {
    if (track.kind != draft::TrackKind::video) {
      continue;
    }
    const auto rt_track =
        id_registry_.find_track(draft::DraftIdRegistry::make_track_key({}, track.id));
    if (!rt_track.has_value()) {
      continue;
    }
    for (const draft::DraftClip& clip : track.clips) {
      const auto rt_clip =
          id_registry_.find_clip(draft::DraftIdRegistry::make_clip_key({}, track.id, clip.id));
      if (!rt_clip.has_value()) {
        continue;
      }
      const auto rt_it = runtime_clips.find(make_rt_key(*rt_track, *rt_clip));
      if (rt_it == runtime_clips.end()) {
        continue;
      }
      const core::Clip& compiled_clip = *rt_it->second;
      VideoClipEntry entry;
      entry.track_id = track.id;
      entry.clip_id = clip.id;
      entry.runtime_track_id = *rt_track;
      entry.runtime_clip_id = *rt_clip;
      entry.layer = compiled_clip.layer;
      entry.timeline_start = compiled_clip.timeline_start;
      entry.timeline_end = core::clip_end(compiled_clip);
      entry.offline = compiled_clip.offline;
      entry.is_text = compiled_clip.is_text;
      entry.is_generator = compiled_clip.is_generator;
      if (!compiled_clip.offline && !compiled_clip.is_text) {
        if (const auto asset_it = content_.assets.find(compiled_clip.asset_id);
            asset_it != content_.assets.end()) {
          entry.asset_path = asset_it->second.path;
        }
      }
      if (compiled_clip.is_generator && !compiled_clip.offline) {
        if (const auto gen_it = content_.generator_clips.find(compiled_clip.id);
            gen_it != content_.generator_clips.end()) {
          entry.default_sizing_mode = gen_it->second.default_sizing_mode;
        }
        std::tie(entry.intrinsic_width, entry.intrinsic_height) = resolve_generator_intrinsic_size(
            content_, runtime_.get(), compiled_clip.asset_id, entry.asset_path);
      }
      next->clips.push_back(std::move(entry));
    }
  }

  // 与 CompositorOp 渲染顺序严格相反：最顶层排在下标 0。
  std::stable_sort(next->clips.begin(), next->clips.end(),
                   [](const VideoClipEntry& a, const VideoClipEntry& b) noexcept {
                     if (a.layer != b.layer) return a.layer > b.layer;
                     if (a.runtime_track_id != b.runtime_track_id) {
                       return a.runtime_track_id > b.runtime_track_id;
                     }
                     return a.runtime_clip_id > b.runtime_clip_id;
                   });

  std::unordered_map<std::string, std::size_t> clip_id_counts;
  for (std::size_t i = 0; i < next->clips.size(); ++i) {
    const VideoClipEntry& e = next->clips[i];
    next->by_scoped_key.emplace(e.track_id + "/" + e.clip_id, i);
    ++clip_id_counts[e.clip_id];
  }
  for (std::size_t i = 0; i < next->clips.size(); ++i) {
    const VideoClipEntry& e = next->clips[i];
    if (clip_id_counts[e.clip_id] == 1U) {
      next->by_unique_clip_id.emplace(e.clip_id, i);
    }
  }

  bounds_index_->publish_snapshot(std::move(next));
}

std::optional<ClipBounds> YACutEditor::query_clip_bounds(std::string_view track_id,
                                                         std::string_view clip_id,
                                                         core::Timestamp pts) const {
  if (!bounds_index_ || !runtime_) {
    return std::nullopt;
  }
  const std::shared_ptr<const BoundsSnapshot> snap = bounds_index_->acquire_snapshot();
  if (!snap) {
    return std::nullopt;
  }
  std::string key;
  key.reserve(track_id.size() + 1U + clip_id.size());
  key.append(track_id);
  key.push_back('/');
  key.append(clip_id);
  const auto it = snap->by_scoped_key.find(key);
  if (it == snap->by_scoped_key.end()) {
    return std::nullopt;
  }
  const VideoClipEntry& entry = snap->clips[it->second];
  if (!clip_active_at(entry, pts)) {
    return std::nullopt;
  }
  const core::EffectParamsVersion::Snapshot params = runtime_->params.acquire();
  return evaluate_entry(*bounds_index_, *snap, entry, pts, params.get(), *runtime_);
}

std::optional<ClipBounds> YACutEditor::query_clip_bounds(std::string_view clip_id,
                                                         core::Timestamp pts) const {
  if (!bounds_index_ || !runtime_) {
    return std::nullopt;
  }
  if (const std::size_t slash = clip_id.find('/'); slash != std::string_view::npos) {
    return query_clip_bounds(clip_id.substr(0, slash), clip_id.substr(slash + 1U), pts);
  }
  const std::shared_ptr<const BoundsSnapshot> snap = bounds_index_->acquire_snapshot();
  if (!snap) {
    return std::nullopt;
  }
  const auto it = snap->by_unique_clip_id.find(std::string(clip_id));
  if (it == snap->by_unique_clip_id.end()) {
    return std::nullopt;
  }
  const VideoClipEntry& entry = snap->clips[it->second];
  if (!clip_active_at(entry, pts)) {
    return std::nullopt;
  }
  const core::EffectParamsVersion::Snapshot params = runtime_->params.acquire();
  return evaluate_entry(*bounds_index_, *snap, entry, pts, params.get(), *runtime_);
}

std::optional<ClipBounds> YACutEditor::hit_test(core::Timestamp pts, double norm_x,
                                                double norm_y) const {
  if (!bounds_index_ || !runtime_) {
    return std::nullopt;
  }
  const std::shared_ptr<const BoundsSnapshot> snap = bounds_index_->acquire_snapshot();
  if (!snap || snap->canvas_width == 0U || snap->canvas_height == 0U) {
    return std::nullopt;
  }
  const core::Vec2 pt{
      norm_x * static_cast<double>(snap->canvas_width),
      norm_y * static_cast<double>(snap->canvas_height),
  };
  const core::EffectParamsVersion::Snapshot params = runtime_->params.acquire();
  for (const VideoClipEntry& entry : snap->clips) {
    if (!clip_active_at(entry, pts)) {
      continue;
    }
    auto candidate = evaluate_entry(*bounds_index_, *snap, entry, pts, params.get(), *runtime_);
    if (candidate.has_value() && core::point_in_obb(candidate->bounds, pt)) {
      return candidate;
    }
  }
  return std::nullopt;
}

std::vector<ClipBounds> YACutEditor::query_layer_bounds(core::Timestamp pts) const {
  std::vector<ClipBounds> results;
  if (!bounds_index_ || !runtime_) {
    return results;
  }
  const std::shared_ptr<const BoundsSnapshot> snap = bounds_index_->acquire_snapshot();
  if (!snap) {
    return results;
  }
  const core::EffectParamsVersion::Snapshot params = runtime_->params.acquire();
  results.reserve(snap->clips.size());
  for (const VideoClipEntry& entry : snap->clips) {
    if (!clip_active_at(entry, pts)) {
      continue;
    }
    if (auto candidate =
            evaluate_entry(*bounds_index_, *snap, entry, pts, params.get(), *runtime_);
        candidate.has_value()) {
      results.push_back(std::move(*candidate));
    }
  }
  return results;
}

}  // namespace yacut::editor
