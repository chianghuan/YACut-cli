// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/editor.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/effect_gpu_cache.hpp"
#include "yacut/editor/export_checkpoint.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/editor/editor_pipeline.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

}  // namespace

namespace {

bool resolve_prefer_float16(WorkingPrecision precision, WorkingColorSpace color_space) noexcept {
  if (precision == WorkingPrecision::float16) {
    return true;
  }
  if (precision == WorkingPrecision::bit8) {
    return false;
  }
  if (color_space == WorkingColorSpace::bt2020_hdr || color_space == WorkingColorSpace::aces_cg) {
    return true;
  }
#if defined(__ANDROID__) || defined(__OHOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
  return false;
#else
  return true;
#endif
}

hal::ColorPrimaries resolve_working_primaries(WorkingColorSpace color_space) noexcept {
  switch (color_space) {
    case WorkingColorSpace::display_p3:
      return hal::ColorPrimaries::display_p3;
    case WorkingColorSpace::bt2020_hdr:
      return hal::ColorPrimaries::bt2020;
    case WorkingColorSpace::aces_cg:
      return hal::ColorPrimaries::aces_ap1;
    case WorkingColorSpace::bt709_sdr:
      return hal::ColorPrimaries::bt709;
  }
  return hal::ColorPrimaries::bt709;
}

bool wants_color_management(const EditorConfig& cfg) noexcept {
  return cfg.working_color_space == WorkingColorSpace::aces_cg || cfg.color_management.enabled ||
         !cfg.color_management.ocio_config_path.empty() ||
         !cfg.color_management.creative_lut_cube_path.empty();
}

bool has_yafx_suffix(std::string_view path) noexcept {
  constexpr std::string_view kSuffix = ".yafx";
  if (path.size() < kSuffix.size()) {
    return false;
  }
  const std::size_t offset = path.size() - kSuffix.size();
  for (std::size_t i = 0; i < kSuffix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(path[offset + i])) != kSuffix[i]) {
      return false;
    }
  }
  return true;
}

std::string lowercase_ext(const std::filesystem::path& p) {
  std::string ext = p.extension().string();
  for (char& c : ext) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return ext;
}

bool is_vector_asset_path(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return false;
  }
  const std::string ext = lowercase_ext(path);
  return ext == ".svg" || ext == ".lot" || ext == ".lottie" || ext == ".json";
}

bool is_effect_package_path(const std::filesystem::path& path) {
  if (has_yafx_suffix(path.string())) {
    return true;
  }
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec) && !ec) {
    return std::filesystem::is_regular_file(path / "manifest.json", ec) ||
           std::filesystem::is_regular_file(path / "package.json", ec);
  }
  return false;
}

template <typename StampEntry>
std::vector<StampEntry> compute_fs_stamp(const std::filesystem::path& root) {
  std::vector<StampEntry> out;
  std::error_code ec;
  if (std::filesystem::is_regular_file(root, ec) && !ec) {
    const auto sz = std::filesystem::file_size(root, ec);
    const auto wt = std::filesystem::last_write_time(root, ec);
    if (!ec) {
      const auto ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(wt.time_since_epoch()).count();
      out.push_back(StampEntry{root.filename().string(), static_cast<std::uint64_t>(sz), ns});
    }
    return out;
  }
  if (!std::filesystem::is_directory(root, ec) || ec) {
    return out;
  }
  for (const auto& entry : std::filesystem::recursive_directory_iterator(
           root, std::filesystem::directory_options::skip_permission_denied, ec)) {
    if (ec) {
      break;
    }
    std::error_code fec;
    if (!entry.is_regular_file(fec) || fec) {
      continue;
    }
    const auto rel = std::filesystem::relative(entry.path(), root, fec);
    if (fec) {
      continue;
    }
    const auto sz = entry.file_size(fec);
    const auto wt = entry.last_write_time(fec);
    if (fec) {
      continue;
    }
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(wt.time_since_epoch()).count();
    out.push_back(StampEntry{rel.generic_string(), static_cast<std::uint64_t>(sz), ns});
  }
  std::sort(out.begin(), out.end(),
            [](const StampEntry& a, const StampEntry& b) { return a.rel_path < b.rel_path; });
  return out;
}

bool audio_track_membership_equal(const draft::DraftDocument& prev,
                                  const draft::DraftDocument& next) {
  if (!prev.topology || !next.topology) {
    return prev.topology == next.topology;
  }
  const draft::DraftParams empty_params{};
  const draft::DraftParams& p = prev.params ? *prev.params : empty_params;
  const draft::DraftParams& n = next.params ? *next.params : empty_params;
  auto is_static_zero = [](const core::AnimTrack<double>& v) noexcept {
    return v.is_constant() && v.constant <= 0.0;
  };
  for (const draft::DraftTrack& track : prev.topology->tracks) {
    const bool prev_t_zero = is_static_zero(p.track_params(track.id).volume);
    const bool next_t_zero = is_static_zero(n.track_params(track.id).volume);
    for (const draft::DraftClip& clip : track.clips) {
      if (clip.kind == draft::ClipKind::image || clip.kind == draft::ClipKind::text ||
          clip.kind == draft::ClipKind::adjustment || clip.kind == draft::ClipKind::generator) {
        continue;
      }
      const bool prev_off =
          (clip.kind == draft::ClipKind::video && !clip.has_audio) || prev_t_zero ||
          is_static_zero(p.clip_params(track.id, clip.id).volume);
      const bool next_off =
          (clip.kind == draft::ClipKind::video && !clip.has_audio) || next_t_zero ||
          is_static_zero(n.clip_params(track.id, clip.id).volume);
      if (prev_off != next_off) {
        return false;
      }
    }
  }
  return true;
}

std::vector<SubtitleTrackEntry> compile_subtitle_tracks(
    const draft::DraftDocument& doc, const draft::DraftIdRegistry& id_registry,
    const AssetTable& assets) {
  std::vector<SubtitleTrackEntry> out;
  if (!doc.topology) {
    return out;
  }
  const draft::DraftParams empty_params{};
  const draft::DraftParams& params = doc.params ? *doc.params : empty_params;
  for (const draft::DraftTrack& track : doc.topology->tracks) {
    if (track.kind != draft::TrackKind::subtitle) {
      continue;
    }
    SubtitleTrackEntry entry;
    entry.id = track.id;
    entry.language = track.language;
    if (!track.asset_id.empty()) {
      if (const auto aid = id_registry.find_asset(track.asset_id); aid.has_value()) {
        if (const auto it = assets.find(*aid); it != assets.end()) {
          entry.asset_path = it->second.path;
        }
      }
      if (entry.language.empty() && doc.media != nullptr) {
        if (const auto ait = doc.media->assets.find(track.asset_id);
            ait != doc.media->assets.end()) {
          entry.language = ait->second.language;
        }
      }
    }
    const std::int64_t auto_end_ms = draft::resolve_auto_end_ms(*doc.topology);
    entry.clips.reserve(track.clips.size());
    for (const draft::DraftClip& clip : track.clips) {
      const std::int64_t resolved_end_ms = draft::resolve_clip_end_ms(clip, auto_end_ms);
      if (clip.kind != draft::ClipKind::text || resolved_end_ms <= clip.timeline_start_ms) {
        continue;
      }
      const draft::TextStyleParams style = draft::resolve_text_style(
          params.track_params(track.id).text_style, &clip,
          params.clip_params(track.id, clip.id).text_style);
      SubtitleClipEntry c;
      c.id = clip.id;
      c.timeline_start_ms = clip.timeline_start_ms;
      c.timeline_end_ms = resolved_end_ms;
      c.text = style.text;
      c.font_family = style.font_family;
      c.font_size = style.font_size.constant;
      c.bold = style.font_weight >= 600U;
      c.italic = style.italic;
      c.underline = style.underline;
      c.color = style.color;
      c.stroke_color = style.stroke_color;
      c.stroke_width = style.stroke_width;
      entry.clips.push_back(std::move(c));
    }
    out.push_back(std::move(entry));
  }
  return out;
}

std::uint64_t next_text_snapshot_generation() noexcept {
  static std::atomic<std::uint64_t> gen{1};
  return gen.fetch_add(1, std::memory_order_relaxed);
}

std::shared_ptr<const TextRuntimeSnapshot> compile_text_runtime_snapshot(
    const draft::DraftDocument& doc, const draft::DraftIdRegistry& id_registry,
    const AssetTable& assets, std::uint32_t canvas_w, std::uint32_t canvas_h,
    text::FontRegistrySnapshot fonts) {
  auto snap = std::make_shared<TextRuntimeSnapshot>();
  snap->generation = next_text_snapshot_generation();
  snap->logical_canvas_width = canvas_w;
  snap->logical_canvas_height = canvas_h;
  snap->fonts = std::move(fonts);
  if (!doc.topology) {
    return snap;
  }
  const draft::DraftParams empty_params{};
  const draft::DraftParams& params = doc.params ? *doc.params : empty_params;
  const std::int64_t auto_end_ms = draft::resolve_auto_end_ms(*doc.topology);

  for (const draft::DraftTrack& track : doc.topology->tracks) {
    const auto rt_track =
        id_registry.find_track(draft::DraftIdRegistry::make_track_key({}, track.id));
    const draft::DraftTrackParams& tp = params.track_params(track.id);

    if (track.kind == draft::TrackKind::video) {
      if (!rt_track.has_value()) {
        continue;
      }
      const core::TrackId video_track_id = *rt_track;
      for (const draft::DraftClip& clip : track.clips) {
        const std::int64_t resolved_end_ms = draft::resolve_clip_end_ms(clip, auto_end_ms);
        if (clip.kind != draft::ClipKind::text || resolved_end_ms <= clip.timeline_start_ms) {
          continue;
        }
        const auto rt_clip =
            id_registry.find_clip(draft::DraftIdRegistry::make_clip_key({}, track.id, clip.id));
        if (!rt_clip.has_value()) {
          continue;
        }
        const draft::DraftClipParams& cp = params.clip_params(track.id, clip.id);
        TextClipRuntimeData data;
        data.clip_id = *rt_clip;
        data.track_id = video_track_id;
        data.draft_track_id = track.id;
        data.draft_clip_id = clip.id;
        data.timeline_start = std::chrono::milliseconds(clip.timeline_start_ms);
        data.timeline_end = std::chrono::milliseconds(resolved_end_ms);
        data.style = draft::resolve_text_style(tp.text_style, &clip, cp.text_style);
        data.spans = cp.text_style.spans;
        data.words = clip.words;
        snap->text_clips.emplace(*rt_clip, std::move(data));
      }
      continue;
    }

    if (track.kind == draft::TrackKind::subtitle) {
      SubtitleTrackRuntimeData tr;
      tr.track_id = track.id;
      tr.language = track.language;
      tr.is_default = track.is_default;
      tr.forced = track.forced;
      tr.sdh = track.sdh;
      tr.offset_ms = track.offset_ms;
      tr.source_in_ms = track.source_in_ms;
      tr.track_style = tp.text_style;
      tr.position = tp.subtitle_position;
      if (!track.asset_id.empty()) {
        if (const auto aid = id_registry.find_asset(track.asset_id); aid.has_value()) {
          if (const auto it = assets.find(*aid); it != assets.end()) {
            tr.asset_path = it->second.path;
          }
        }
        if (tr.language.empty() && doc.media != nullptr) {
          if (const auto ait = doc.media->assets.find(track.asset_id);
              ait != doc.media->assets.end()) {
            tr.language = ait->second.language;
          }
        }
      }
      tr.inline_clips.reserve(track.clips.size());
      for (const draft::DraftClip& clip : track.clips) {
        const std::int64_t resolved_end_ms = draft::resolve_clip_end_ms(clip, auto_end_ms);
        if (clip.kind != draft::ClipKind::text || resolved_end_ms <= clip.timeline_start_ms) {
          continue;
        }
        const draft::DraftClipParams& cp = params.clip_params(track.id, clip.id);
        TextClipRuntimeData data;
        if (const auto rt_clip = id_registry.find_clip(
                draft::DraftIdRegistry::make_clip_key({}, track.id, clip.id));
            rt_clip.has_value()) {
          data.clip_id = *rt_clip;
        }
        if (rt_track.has_value()) {
          data.track_id = rt_track.value_or(data.track_id);
        }
        data.draft_track_id = track.id;
        data.draft_clip_id = clip.id;
        data.timeline_start = std::chrono::milliseconds(clip.timeline_start_ms);
        data.timeline_end = std::chrono::milliseconds(resolved_end_ms);
        data.style = draft::resolve_text_style(tp.text_style, &clip, cp.text_style);
        data.spans = cp.text_style.spans;
        data.words = clip.words;
        tr.inline_clips.push_back(std::move(data));
      }
      snap->subtitle_tracks.push_back(std::move(tr));
    }
  }
  return snap;
}

std::chrono::nanoseconds compute_max_subtitle_end(const EditorContent& content) noexcept {
  std::chrono::nanoseconds max_end{0};
  for (const SubtitleTrackEntry& track : content.subtitle_tracks) {
    for (const SubtitleClipEntry& clip : track.clips) {
      if (clip.timeline_end_ms > 0) {
        max_end = std::max(max_end,
                           std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::milliseconds(clip.timeline_end_ms)));
      }
    }
  }
  if (content.text_snapshot) {
    for (const auto& [clip_id, data] : content.text_snapshot->text_clips) {
      (void)clip_id;
      max_end = std::max(max_end, data.timeline_end);
    }
  }
  return max_end;
}

core::Task<void> preload_fonts_task(text::FontRegistrySnapshot snap) {
  static_cast<void>(snap.preload_all());
  co_return;
}

text::FontRegistrySnapshot register_and_prewarm_fonts(
    EditorRuntime& runtime, const std::unordered_map<std::string, FontAssetEntry>& font_assets) {
  if (!runtime.font_registry) {
    return {};
  }
  runtime.font_registry->clear_draft_fonts();
  bool any_registered = false;
  for (const auto& [font_id, entry] : font_assets) {
    if (entry.path.empty()) {
      continue;
    }
    if (runtime.font_registry->register_font_path(font_id, entry.path, entry.face_index).ok()) {
      any_registered = true;
    }
  }
  text::FontRegistrySnapshot snap = runtime.font_registry->clone_snapshot();
  if (any_registered) {
    core::dispatch_on(runtime.prewarm, preload_fonts_task(snap));
  }
  return snap;
}

bool is_default_player_config(const PlayerConfig& cfg) noexcept {
  return !cfg.fps.has_value() && cfg.fill_mode == core::FillMode::aspect_fit &&
         cfg.preview_scale == 1.0F && cfg.allow_silent_audio_fallback;
}

}  // namespace

struct YACutEditor::RuntimeEventHub {
  std::mutex mutex;
  RuntimeEventCallback callback;
  std::atomic<bool> device_lost_pending{false};

  void set_callback(RuntimeEventCallback cb) {
    std::lock_guard<std::mutex> lock(mutex);
    callback = std::move(cb);
  }

  void dispatch(const RuntimeEvent& event) {
    if (event.kind == RuntimeEventKind::device_lost) {
      device_lost_pending.store(true, std::memory_order_release);
    }
    RuntimeEventCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex);
      cb = callback;
    }
    if (cb) {
      cb(event);
    }
  }
};

YACutEditor::YACutEditor(EditorConfig config)
    : config_(std::move(config)),
      runtime_(std::make_shared<EditorRuntime>(config_.fps)),
      runtime_events_(std::make_shared<RuntimeEventHub>()),
      player_(std::unique_ptr<YACutPlayer>(new YACutPlayer())),
      exporter_(std::unique_ptr<YACutExporter>(new YACutExporter())),
      grabber_(std::unique_ptr<YACutGrabber>(new YACutGrabber())),
      bounds_index_(make_bounds_index()) {
  runtime_->decode_session_soft_limit = config_.decode_session_soft_limit;
  runtime_->prefer_float16_working_space =
      resolve_prefer_float16(config_.working_precision, config_.working_color_space);
  runtime_->working_primaries = resolve_working_primaries(config_.working_color_space);
  runtime_->working_hdr_passthrough =
      (config_.working_color_space == WorkingColorSpace::bt2020_hdr ||
       config_.working_color_space == WorkingColorSpace::aces_cg);
  if (runtime_->font_registry) {
    runtime_->font_registry->set_discovery_mode(config_.font_discovery_mode);
    if (config_.enable_bundled_default_fonts) {
      static_cast<void>(
          runtime_->font_registry->register_bundled_default_fonts(config_.bundled_fonts_dir));
    }
  }
  player_->set_runtime_event_callback(
      [hub = runtime_events_](const RuntimeEvent& event) { hub->dispatch(event); });
}

Expected<std::unique_ptr<YACutEditor>> YACutEditor::create(EditorConfig config) {
  if (config.asset_opener == nullptr || !config.fps.valid()) {
    return ErrorCode::invalid_argument;
  }
  std::shared_ptr<const core::IColorManagementBackend> color_backend;
  if (wants_color_management(config)) {
    auto created = core::create_color_management_backend(config.color_management);
    if (!created) {
      return created.error();
    }
    color_backend = std::shared_ptr<const core::IColorManagementBackend>(std::move(created.value()));
  }
  auto editor = std::unique_ptr<YACutEditor>(new YACutEditor(std::move(config)));
  editor->runtime_->color_backend = std::move(color_backend);
  return editor;
}

YACutEditor::~YACutEditor() {
  if (runtime_events_) {
    runtime_events_->set_callback(nullptr);
  }
  static_cast<void>(release_resources());
}

const core::IColorManagementBackend* YACutEditor::color_management() const noexcept {
  return runtime_ ? runtime_->color_backend.get() : nullptr;
}

Expected<std::unique_ptr<YACutEditor>> YACutEditor::clone() const {
  auto copy = std::unique_ptr<YACutEditor>(new YACutEditor(config_));
  copy->content_ = content_;
  copy->document_ = document_;
  copy->last_change_level_ = last_change_level_;
  copy->rebuild_count_ = rebuild_count_;
  copy->id_registry_ = id_registry_;
  copy->warnings_ = warnings_;
  copy->track_order_ = track_order_;
  copy->loaded_ = loaded_;
  copy->registered_effect_packages_ = registered_effect_packages_;
  copy->watched_asset_stamps_ = watched_asset_stamps_;
  copy->runtime_->metrics_owner = runtime_->metrics_owner;
  copy->runtime_->metrics = runtime_->metrics_owner.get();
  copy->runtime_->decode_session_soft_limit = runtime_->decode_session_soft_limit;
  copy->runtime_->color_backend = runtime_->color_backend;
  copy->runtime_->effect_packages =
      runtime_->effect_packages ? runtime_->effect_packages->clone_snapshot()
                                : std::make_shared<effect::EffectPackageRegistry>();
  if (copy->runtime_->font_registry) {
    for (const auto& [font_id, entry] : content_.font_assets) {
      if (!entry.path.empty()) {
        static_cast<void>(
            copy->runtime_->font_registry->register_font_path(font_id, entry.path, entry.face_index));
      }
    }
  }
  if (auto tsnap = runtime_->text_snapshot.acquire()) {
    copy->runtime_->text_snapshot.publish(std::move(tsnap));
  }
  runtime_->backends.copy_to(copy->runtime_->backends);
  if (core::EffectParamsVersion::Snapshot snap = runtime_->params.acquire()) {
    auto cloned_params = std::make_shared<core::EffectParams>(*snap);
    copy->runtime_->params.publish(std::move(cloned_params));
  }
  copy->publish_bounds_snapshot();
  return copy;
}

Status YACutEditor::load(std::string_view json) {
  if ((target_ == EditorTarget::exporter && exporter_->running()) ||
      (target_ == EditorTarget::grabber && grabber_->batch_running())) {
    return ErrorCode::invalid_argument;
  }

  Expected<draft::ParseResult> parsed = draft::parse_draft(json);
  if (!parsed) {
    // 结构错误：此前加载的画布、时间线与参数一律保持原状。
    return parsed.error();
  }
  return load_document_impl(parsed.value().document, std::move(parsed.value().warnings));
}

Status YACutEditor::load(const draft::DraftDocument& document) {
  if ((target_ == EditorTarget::exporter && exporter_->running()) ||
      (target_ == EditorTarget::grabber && grabber_->batch_running())) {
    return ErrorCode::invalid_argument;
  }
  if (!document.media || !document.topology || document.media->canvas.width == 0U ||
      document.media->canvas.height == 0U) {
    return ErrorCode::invalid_argument;
  }
  return load_document_impl(document, {});
}

Status YACutEditor::update_params(const draft::DraftParams& next_params) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if ((target_ == EditorTarget::exporter && exporter_->running()) ||
      (target_ == EditorTarget::grabber && grabber_->batch_running())) {
    return ErrorCode::invalid_argument;
  }

  draft::DraftDocument next_doc = document_;
  next_doc.params = std::make_shared<draft::DraftParams>(next_params);

  if (draft::diff_draft_level(document_, next_doc) == draft::DraftChangeLevel::none) {
    last_change_level_ = draft::DraftChangeLevel::none;
    return {};
  }

  // L1 参数变更（视频变换/旋转/锚点/透明度/裁剪 + 音频音量/静音/淡入淡出）：
  // 只要未改变音频轨启停归属，均允许播放中实时原子发布，零 rebuild；暂停/停止态自动刷静帧上屏。
  if (audio_track_membership_equal(document_, next_doc)) {
    auto compiled_params =
        std::make_shared<core::EffectParams>(draft::build_effect_params(next_doc, id_registry_));
    runtime_->params.publish(std::move(compiled_params));
    content_.subtitle_tracks = compile_subtitle_tracks(next_doc, id_registry_, content_.assets);
    text::FontRegistrySnapshot reused_fonts =
        content_.text_snapshot ? content_.text_snapshot->fonts
                               : (runtime_->font_registry ? runtime_->font_registry->clone_snapshot()
                                                          : text::FontRegistrySnapshot{});
    content_.text_snapshot = compile_text_runtime_snapshot(
        next_doc, id_registry_, content_.assets, content_.canvas_width, content_.canvas_height,
        std::move(reused_fonts));
    runtime_->text_snapshot.publish(content_.text_snapshot);
    document_ = std::move(next_doc);
    last_change_level_ = draft::DraftChangeLevel::l1_params;
    if (target_ == EditorTarget::player) {
      static_cast<void>(player_->refresh_current_frame());
    } else if (target_ == EditorTarget::grabber) {
      grabber_->update_content(content_);
    } else if (target_ == EditorTarget::exporter) {
      exporter_->update_draft_context(content_, compute_draft_context_hash(),
                                      collect_extra_external_paths());
    }
    return {};
  }

  // 静态 volume 0 <-> >0 切换了音频轨启停归属：走常规编译与重建路径。
  return load_document_impl(next_doc, {});
}

Status YACutEditor::update_params(const std::function<void(draft::DraftParams&)>& mutator) {
  if (!mutator) {
    return ErrorCode::invalid_argument;
  }
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  draft::DraftParams next_params =
      document_.params ? *document_.params : draft::DraftParams{};
  mutator(next_params);
  return update_params(next_params);
}

Status YACutEditor::update_params(std::string_view params_patch_json) {
  if (!loaded_ || !document_.topology) {
    return ErrorCode::not_ready;
  }
  if ((target_ == EditorTarget::exporter && exporter_->running()) ||
      (target_ == EditorTarget::grabber && grabber_->batch_running())) {
    return ErrorCode::invalid_argument;
  }
  draft::DraftParams next_params =
      document_.params ? *document_.params : draft::DraftParams{};
  std::vector<std::string> patch_warnings;
  if (const Status patched = draft::apply_params_patch(next_params, *document_.topology,
                                                       params_patch_json, &patch_warnings);
      !patched.ok()) {
    return patched;
  }
  const Status updated = update_params(next_params);
  if (updated.ok() && !patch_warnings.empty()) {
    warnings_ = std::move(patch_warnings);
  }
  return updated;
}

Status YACutEditor::load_document_impl(const draft::DraftDocument& next_doc,
                                       std::vector<std::string> parse_warnings) {
  const bool was_loaded = loaded_;
  draft::DraftChangeLevel level =
      was_loaded ? draft::diff_draft_level(document_, next_doc) : draft::DraftChangeLevel::l3_media;

  // 在 none / l1_params 短路前执行磁盘 FsStamp -> reload_from_path() -> SHA-256 热更检测：
  // - 仅 .lua / .frag / 包内素材 / .svg/.lot 内容变化时原地热更，保留全部热视频 ClipDecodeSession；
  // - 若 manifest.outputs[] / kind / view_box 结构变化或重新加载失败，则升级至 L2 完整重建。
  bool hot_reloaded_body = false;
  bool escalate_to_l2 = false;
  if (was_loaded &&
      (level == draft::DraftChangeLevel::none || level == draft::DraftChangeLevel::l1_params) &&
      !watched_asset_stamps_.empty()) {
    for (auto& [asset_path, state] : watched_asset_stamps_) {
      const std::vector<FsEntryStamp> cur_stamp =
          compute_fs_stamp<FsEntryStamp>(std::filesystem::path(asset_path));
      if (cur_stamp == state.stamp) {
        continue;
      }
      if (state.is_effect_package) {
        if (!runtime_ || !runtime_->effect_packages) {
          escalate_to_l2 = true;
          break;
        }
        auto reloaded = runtime_->effect_packages->reload_from_path(asset_path);
        if (!reloaded || !reloaded.value()) {
          escalate_to_l2 = true;
          break;
        }
        const effect::EffectPackage& pkg = *reloaded.value();
        state.stamp = cur_stamp;
        const bool has_vb = pkg.manifest.view_box.has_value() && pkg.manifest.view_box->valid();
        const std::uint32_t vb_w = has_vb ? pkg.manifest.view_box->width : 0U;
        const std::uint32_t vb_h = has_vb ? pkg.manifest.view_box->height : 0U;
        const bool structural_changed =
            (pkg.manifest.outputs != state.pkg_outputs) ||
            (static_cast<std::uint8_t>(pkg.manifest.kind) != state.pkg_kind) ||
            (has_vb != state.pkg_has_view_box) || (vb_w != state.pkg_view_box_w) ||
            (vb_h != state.pkg_view_box_h);
        state.sha256 = pkg.sha256;
        if (structural_changed) {
          state.pkg_outputs = pkg.manifest.outputs;
          state.pkg_kind = static_cast<std::uint8_t>(pkg.manifest.kind);
          state.pkg_has_view_box = has_vb;
          state.pkg_view_box_w = vb_w;
          state.pkg_view_box_h = vb_h;
          escalate_to_l2 = true;
          break;
        }
        hot_reloaded_body = true;
      } else {
        state.stamp = cur_stamp;
        hot_reloaded_body = true;
      }
    }
    if (escalate_to_l2) {
      level = draft::DraftChangeLevel::l2_topology;
    }
  }

  if (was_loaded && level == draft::DraftChangeLevel::none) {
    // 播放中不接受 load() 重载（播放态调参请使用 update_params()）。
    if (target_ == EditorTarget::player &&
        player_->snapshot().state == core::TransportState::playing) {
      return ErrorCode::invalid_argument;
    }
    warnings_ = std::move(parse_warnings);
    last_change_level_ = draft::DraftChangeLevel::none;
    if (hot_reloaded_body) {
      publish_bounds_snapshot();
      if (target_ == EditorTarget::player) {
        static_cast<void>(player_->refresh_current_frame());
      } else if (target_ == EditorTarget::grabber) {
        grabber_->update_content(content_);
      } else if (target_ == EditorTarget::exporter) {
        exporter_->update_draft_context(content_, compute_draft_context_hash(),
                                        collect_extra_external_paths());
      }
    }
    return {};
  }

  if (was_loaded && level == draft::DraftChangeLevel::l1_params &&
      audio_track_membership_equal(document_, next_doc)) {
    // 播放中不接受 load() 重载（播放态调参请使用 update_params()）。
    if (target_ == EditorTarget::player &&
        player_->snapshot().state == core::TransportState::playing) {
      return ErrorCode::invalid_argument;
    }
    auto compiled_params =
        std::make_shared<core::EffectParams>(draft::build_effect_params(next_doc, id_registry_));
    runtime_->params.publish(std::move(compiled_params));
    content_.subtitle_tracks = compile_subtitle_tracks(next_doc, id_registry_, content_.assets);
    text::FontRegistrySnapshot reused_fonts =
        content_.text_snapshot ? content_.text_snapshot->fonts
                               : (runtime_->font_registry ? runtime_->font_registry->clone_snapshot()
                                                          : text::FontRegistrySnapshot{});
    content_.text_snapshot = compile_text_runtime_snapshot(
        next_doc, id_registry_, content_.assets, content_.canvas_width, content_.canvas_height,
        std::move(reused_fonts));
    runtime_->text_snapshot.publish(content_.text_snapshot);
    document_ = next_doc;
    warnings_ = std::move(parse_warnings);
    last_change_level_ = draft::DraftChangeLevel::l1_params;
    if (hot_reloaded_body) {
      publish_bounds_snapshot();
    }
    if (target_ == EditorTarget::player) {
      static_cast<void>(player_->refresh_current_frame());
    } else if (target_ == EditorTarget::grabber) {
      grabber_->update_content(content_);
    } else if (target_ == EditorTarget::exporter) {
      exporter_->update_draft_context(content_, compute_draft_context_hash(),
                                      collect_extra_external_paths());
    }
    return {};
  }

  draft::PathResolver paths(config_.resource_root);
  draft::DraftIdRegistry next_id_registry = id_registry_;
  Expected<draft::LoadResult> loaded =
      draft::compile_draft(next_doc, paths, *config_.asset_opener, &next_id_registry);
  if (!loaded) {
    // 结构错误：此前加载的画布、时间线与参数一律保持原状。
    return loaded.error();
  }

  draft::LoadResult& result = loaded.value();
  EditorContent next;
  next.timeline = std::move(result.timeline);
  next.assets.reserve(result.asset_paths.size());
  for (auto& [asset_id, path] : result.asset_paths) {
    next.assets.emplace(asset_id, AssetEntry{std::move(path)});
  }
  next.track_kinds.reserve(result.track_kinds.size());
  for (const auto& [track, kind] : result.track_kinds) {
    if (kind == draft::TrackKind::subtitle) {
      continue;
    }
    next.track_kinds.emplace(track, kind == draft::TrackKind::audio ? TrackKind::audio
                                                                    : TrackKind::video);
  }
  next.subtitle_tracks = compile_subtitle_tracks(result.document, next_id_registry, next.assets);
  if (result.document.media) {
    for (const auto& [asset_key, asset] : result.document.media->assets) {
      if (asset.kind != draft::AssetKind::font) {
        continue;
      }
      const std::string& fid = asset.id.empty() ? asset_key : asset.id;
      if (const auto aid = next_id_registry.find_asset(fid); aid.has_value()) {
        if (const auto pit = next.assets.find(*aid); pit != next.assets.end()) {
          next.font_assets.emplace(fid, FontAssetEntry{pit->second.path, asset.face_index});
        }
      }
    }
  }
  text::FontRegistrySnapshot font_snap = register_and_prewarm_fonts(*runtime_, next.font_assets);
  next.text_snapshot = compile_text_runtime_snapshot(
      result.document, next_id_registry, next.assets, result.canvas_width, result.canvas_height,
      std::move(font_snap));
  runtime_->text_snapshot.publish(next.text_snapshot);
  next.track_modifiers = std::move(result.track_modifiers);
  next.clip_effects = std::move(result.clip_effects);
  next.generator_clips = std::move(result.generator_clips);
  for (const auto& [asset_id, idt] : result.asset_idts) {
    AssetIdtEntry entry;
    entry.lut_path = idt.resolved_lut_path;
    entry.output_transfer = idt.output_transfer;
    entry.output_primaries = idt.output_primaries;
    if (idt.color_override.has_value() && !idt.color_override->empty()) {
      core::ColorInfo ci;
      ci.primaries = idt.color_override->primaries;
      ci.transfer = idt.color_override->transfer;
      ci.matrix = idt.color_override->matrix;
      ci.range = idt.color_override->range;
      entry.color_override = ci;
    }
    next.asset_idts.emplace(asset_id, std::move(entry));
  }

  // 收集转场、片段特效与生成器显式引用的特效包 AssetId，并为 .yafx / 裸目录资源包与逻辑 package_id 建立绑定及预加载。
  std::unordered_set<core::AssetId> referenced_package_ids;
  for (const auto& [track_id, modifier] : next.track_modifiers) {
    (void)track_id;
    for (const core::TransitionBindingSpec& tr : modifier.transitions) {
      if (tr.package_asset_id != 0) {
        referenced_package_ids.insert(tr.package_asset_id);
      }
    }
    for (const core::ClipEffectSpec& fx : modifier.adjustment_effects) {
      if (fx.package_asset_id != 0) {
        referenced_package_ids.insert(fx.package_asset_id);
      }
    }
  }
  for (const auto& [clip_id, fx_list] : next.clip_effects) {
    (void)clip_id;
    for (const core::ClipEffectSpec& fx : fx_list) {
      if (fx.package_asset_id != 0) {
        referenced_package_ids.insert(fx.package_asset_id);
      }
    }
  }
  for (const core::Clip& clip : next.timeline.clips()) {
    if (clip.is_generator && !clip.offline && clip.asset_id != 0) {
      if (const auto bit = result.asset_bindings.find(clip.asset_id);
          bit != result.asset_bindings.end() &&
          (bit->second.is_logical_effect_package ||
           is_effect_package_path(std::filesystem::path(bit->second.resolved_path)))) {
        referenced_package_ids.insert(clip.asset_id);
      }
    }
  }

  std::unordered_set<core::AssetId> failed_package_ids;
  std::unordered_map<core::AssetId, std::shared_ptr<const effect::EffectPackage>> loaded_packages;
  std::unordered_map<std::string, WatchedAssetState> next_watched_stamps;
  for (const auto& [asset_id, binding] : result.asset_bindings) {
    if (binding.is_logical_effect_package) {
      next.effect_package_bindings.emplace(
          asset_id, EffectPackageAssetBinding{binding.logical_id, /*is_logical_id=*/true});
      if (runtime_->effect_packages != nullptr) {
        if (auto pkg = runtime_->effect_packages->find_by_id(binding.logical_id)) {
          loaded_packages.emplace(asset_id, std::move(pkg));
        } else {
          result.warnings.push_back("effect package '" + binding.logical_id +
                                    "' is not registered; falling back until registered");
        }
      }
    } else if (is_effect_package_path(std::filesystem::path(binding.resolved_path)) ||
               referenced_package_ids.count(asset_id) > 0U) {
      if (runtime_->effect_packages != nullptr) {
        auto pkg = runtime_->effect_packages->reload_from_path(binding.resolved_path);
        if (pkg && pkg.value()) {
          next.effect_package_bindings.emplace(
              asset_id, EffectPackageAssetBinding{binding.resolved_path, /*is_logical_id=*/false});
          const effect::EffectPackage& p = *pkg.value();
          WatchedAssetState ws;
          ws.stamp = compute_fs_stamp<FsEntryStamp>(std::filesystem::path(binding.resolved_path));
          ws.sha256 = p.sha256;
          ws.is_effect_package = true;
          ws.pkg_kind = static_cast<std::uint8_t>(p.manifest.kind);
          ws.pkg_outputs = p.manifest.outputs;
          ws.pkg_has_view_box = p.manifest.view_box.has_value() && p.manifest.view_box->valid();
          if (ws.pkg_has_view_box) {
            ws.pkg_view_box_w = p.manifest.view_box->width;
            ws.pkg_view_box_h = p.manifest.view_box->height;
          }
          next_watched_stamps.insert_or_assign(binding.resolved_path, std::move(ws));
          loaded_packages.emplace(asset_id, std::move(pkg.value()));
        } else {
          failed_package_ids.insert(asset_id);
          result.warnings.push_back("effect package '" + binding.draft_id +
                                    "': failed to load '" + binding.resolved_path +
                                    "'; falling back");
        }
      }
    } else if (is_vector_asset_path(std::filesystem::path(binding.resolved_path))) {
      WatchedAssetState ws;
      ws.stamp = compute_fs_stamp<FsEntryStamp>(std::filesystem::path(binding.resolved_path));
      ws.is_effect_package = false;
      next_watched_stamps.insert_or_assign(binding.resolved_path, std::move(ws));
    }
  }

  // 加载失败的 .yafx / 裸目录资产直接降级，避免播放期每帧重复尝试读取损坏归档。
  if (!failed_package_ids.empty()) {
    for (auto& [track_id, modifier] : next.track_modifiers) {
      (void)track_id;
      for (core::TransitionBindingSpec& tr : modifier.transitions) {
        if (failed_package_ids.count(tr.package_asset_id) > 0U) {
          tr.package_asset_id = 0;
          tr.mode = "hard_cut";
        }
      }
      for (core::ClipEffectSpec& fx : modifier.adjustment_effects) {
        if (failed_package_ids.count(fx.package_asset_id) > 0U) {
          fx.package_asset_id = 0;
        }
      }
    }
    for (auto& [clip_id, fx_list] : next.clip_effects) {
      (void)clip_id;
      for (core::ClipEffectSpec& fx : fx_list) {
        if (failed_package_ids.count(fx.package_asset_id) > 0U) {
          fx.package_asset_id = 0;
        }
      }
    }
  }

  // 回填多输出端口数（output_count）、生成器智能默认 sizing_mode 及命名多端口绑定（"mask" -> PortIndex）。
  std::unordered_map<core::EffectId, std::shared_ptr<const effect::EffectPackage>>
      effect_packages_by_id;
  for (auto& [clip_id, fx_list] : next.clip_effects) {
    (void)clip_id;
    for (core::ClipEffectSpec& fx : fx_list) {
      if (const auto pit = loaded_packages.find(fx.package_asset_id);
          pit != loaded_packages.end() && pit->second) {
        fx.output_count = static_cast<core::PortIndex>(
            std::clamp<std::size_t>(pit->second->manifest.outputs.size(), 1U,
                                    effect::kMaxEffectOutputs));
        effect_packages_by_id.insert_or_assign(fx.instance_id, pit->second);
      }
    }
  }
  for (auto& [track_id, modifier] : next.track_modifiers) {
    (void)track_id;
    for (core::ClipEffectSpec& fx : modifier.adjustment_effects) {
      if (const auto pit = loaded_packages.find(fx.package_asset_id);
          pit != loaded_packages.end() && pit->second) {
        fx.output_count = static_cast<core::PortIndex>(
            std::clamp<std::size_t>(pit->second->manifest.outputs.size(), 1U,
                                    effect::kMaxEffectOutputs));
        effect_packages_by_id.insert_or_assign(fx.instance_id, pit->second);
      }
    }
  }
  std::unordered_map<core::TrackId, std::shared_ptr<const effect::EffectPackage>>
      track_generator_packages;
  for (const core::Clip& clip : next.timeline.clips()) {
    if (!clip.is_generator || clip.offline) {
      continue;
    }
    core::GeneratorClipSpec& gspec = next.generator_clips[clip.id];
    if (const auto pit = loaded_packages.find(clip.asset_id);
        pit != loaded_packages.end() && pit->second) {
      gspec.output_count = static_cast<core::PortIndex>(
          std::clamp<std::size_t>(pit->second->manifest.outputs.size(), 1U,
                                  effect::kMaxEffectOutputs));
      if (pit->second->manifest.sizing.has_value()) {
        gspec.default_sizing_mode = (*pit->second->manifest.sizing == "fit_canvas")
                                        ? core::LayerSizingMode::fit_canvas
                                        : core::LayerSizingMode::native_size;
      } else {
        gspec.default_sizing_mode =
            (pit->second->manifest.view_box.has_value() && pit->second->manifest.view_box->valid())
                ? core::LayerSizingMode::native_size
                : core::LayerSizingMode::fit_canvas;
      }
      track_generator_packages.insert_or_assign(clip.track, pit->second);
    } else if (const auto ait = next.assets.find(clip.asset_id);
               ait != next.assets.end() &&
               is_vector_asset_path(std::filesystem::path(ait->second.path))) {
      gspec.output_count = 1U;
      gspec.default_sizing_mode = core::LayerSizingMode::native_size;
    }
  }
  for (auto& [track_id, modifier] : next.track_modifiers) {
    (void)track_id;
    if (modifier.matte_source_port_name.empty()) {
      continue;
    }
    std::shared_ptr<const effect::EffectPackage> src_pkg;
    if (modifier.matte_source_effect.has_value()) {
      if (const auto it = effect_packages_by_id.find(*modifier.matte_source_effect);
          it != effect_packages_by_id.end()) {
        src_pkg = it->second;
      }
    } else if (modifier.matte_source_track.has_value()) {
      if (const auto it = track_generator_packages.find(*modifier.matte_source_track);
          it != track_generator_packages.end()) {
        src_pkg = it->second;
      }
    }
    if (src_pkg) {
      const auto& outs = src_pkg->manifest.outputs;
      const auto found = std::find(outs.begin(), outs.end(), modifier.matte_source_port_name);
      if (found != outs.end()) {
        modifier.matte_source_port =
            static_cast<core::PortIndex>(std::distance(outs.begin(), found));
      } else {
        result.warnings.push_back("matte port '" + modifier.matte_source_port_name +
                                  "' not found in package '" + src_pkg->manifest.id +
                                  "'; falling back to port 0");
        modifier.matte_source_port = 0U;
      }
    }
  }

  next.canvas_width = result.canvas_width;
  next.canvas_height = result.canvas_height;
  next.duration = std::max(next.timeline.duration(), compute_max_subtitle_end(next));

  auto params = std::make_shared<core::EffectParams>(std::move(result.effect_params));

  // 播放器激活态由 rebuild 在管线编译成功后、首帧同步/预热前原子发布新参数，
  // 消除发布晚于 rebuild 的首帧竞态，同时避免 rebuild 失败时污染在播参数。
  bool content_moved = false;
  if (target_ == EditorTarget::player) {
    if (const Status rebuilt = player_->rebuild(next, std::move(params)); !rebuilt.ok()) {
      return rebuilt;
    }
  } else if (target_ == EditorTarget::exporter) {
    // Exporter 已挂载但未在运行：自动封装 detach -> 更新共享管线与内容 -> 按原 ExportConfig 重新 attach 校验。
    // 若新草稿与原 ExportConfig 不兼容则完整回滚至旧草稿与旧导出会话。
    const std::optional<ExportConfig> saved_cfg = active_exporter_config_;
    const EditorContent prev_content = content_;
    const draft::DraftDocument prev_document = document_;
    const auto prev_params = runtime_->params.acquire();
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
    if (shared_pipeline_ && !shared_pipeline_->compile(next).ok()) {
      static_cast<void>(shared_pipeline_->compile(prev_content));
      if (saved_cfg.has_value()) {
        static_cast<void>(attach_exporter(*saved_cfg));
      }
      return ErrorCode::invalid_argument;
    }
    content_ = std::move(next);
    document_ = result.document;
    content_moved = true;
    runtime_->params.publish(std::move(params));
    if (saved_cfg.has_value()) {
      const Status reattached = attach_exporter(*saved_cfg);
      if (!reattached.ok()) {
        content_ = prev_content;
        document_ = prev_document;
        runtime_->params.publish(prev_params);
        if (shared_pipeline_) {
          static_cast<void>(shared_pipeline_->compile(content_));
        }
        static_cast<void>(attach_exporter(*saved_cfg));
        return reattached;
      }
    }
  } else {
    if (shared_pipeline_) {
      // 处于空闲或 Grabber 空闲态但保留了热管线：增量编译更新共享管线。
      if (!shared_pipeline_->compile(next).ok()) {
        return ErrorCode::invalid_argument;
      }
    }
    runtime_->params.publish(std::move(params));
  }

  std::vector<std::string> merged_warnings = std::move(parse_warnings);
  merged_warnings.insert(merged_warnings.end(),
                         std::make_move_iterator(result.warnings.begin()),
                         std::make_move_iterator(result.warnings.end()));

  if (!content_moved) {
    // NOLINTNEXTLINE(bugprone-use-after-move) — guarded by !content_moved
    content_ = std::move(next);
  }
  document_ = std::move(result.document);
  last_change_level_ = level;
  ++rebuild_count_;
  id_registry_ = std::move(next_id_registry);
  track_order_ = std::move(result.track_order);
  watched_asset_stamps_ = std::move(next_watched_stamps);
  warnings_ = std::move(merged_warnings);
  loaded_ = true;
  publish_bounds_snapshot();

  if (target_ == EditorTarget::grabber) {
    grabber_->update_content(content_);
  }
  return {};
}

core::RationalFps YACutEditor::fps() const noexcept { return runtime_->fps; }

Status YACutEditor::register_effect_package(std::string package_id,
                                            const std::filesystem::path& local_path) {
  if (!runtime_ || !runtime_->effect_packages) {
    return ErrorCode::not_ready;
  }
  const std::string key = package_id;
  const Status st =
      runtime_->effect_packages->register_package(std::move(package_id), local_path);
  if (st.ok()) {
    registered_effect_packages_[key] = core::path_to_utf8(local_path);
    if (loaded_ && target_ == EditorTarget::player) {
      static_cast<void>(player_->refresh_current_frame());
    } else if (loaded_ && target_ == EditorTarget::exporter && !exporter_->running()) {
      exporter_->update_draft_context(content_, compute_draft_context_hash(),
                                      collect_extra_external_paths());
    }
  }
  return st;
}

void YACutEditor::unregister_effect_package(std::string_view package_id) {
  if (!runtime_ || !runtime_->effect_packages) {
    return;
  }
  const bool removed = runtime_->effect_packages->unregister_package(package_id);
  registered_effect_packages_.erase(std::string(package_id));
  if (removed && loaded_) {
    if (target_ == EditorTarget::player) {
      static_cast<void>(player_->refresh_current_frame());
    } else if (target_ == EditorTarget::exporter && !exporter_->running()) {
      exporter_->update_draft_context(content_, compute_draft_context_hash(),
                                      collect_extra_external_paths());
    }
  }
}

core::EffectParamsVersion& YACutEditor::effect_params() noexcept { return runtime_->params; }

const core::EffectParamsVersion& YACutEditor::effect_params() const noexcept {
  return runtime_->params;
}

void YACutEditor::set_metrics(std::shared_ptr<core::Metrics> metrics) noexcept {
  // 仅允许在非激活态（EditorTarget::none）替换，避免运行中释放旧 Metrics 导致在途阶段悬垂。
  if (target_ != EditorTarget::none) {
    return;
  }
  std::shared_ptr<core::Metrics> old_owner = std::move(runtime_->metrics_owner);
  runtime_->metrics_owner = std::move(metrics);
  runtime_->metrics = runtime_->metrics_owner.get();
  if (shared_pipeline_) {
    shared_pipeline_->sync_metrics();
  }
}

core::BackendRegistry& YACutEditor::backends() noexcept { return runtime_->backends; }

const core::BackendRegistry& YACutEditor::backends() const noexcept {
  return runtime_->backends;
}

namespace {

const char* effect_kind_label(effect::EffectKind kind) noexcept {
  switch (kind) {
    case effect::EffectKind::transition:
      return "transition";
    case effect::EffectKind::filter:
      return "filter";
    case effect::EffectKind::generator:
      return "generator";
  }
  return "unknown";
}

std::string format_evaluated_value(const core::EvaluatedValue& val) {
  return std::visit(
      [](const auto& v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        char buf[128];
        if constexpr (std::is_same_v<T, double>) {
          std::snprintf(buf, sizeof(buf), "%.4g", v);
          return buf;
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          return std::to_string(v);
        } else if constexpr (std::is_same_v<T, core::BigNumber>) {
          return v.to_string();
        } else if constexpr (std::is_same_v<T, bool>) {
          return v ? "true" : "false";
        } else if constexpr (std::is_same_v<T, core::Vec2>) {
          std::snprintf(buf, sizeof(buf), "[%.4g,%.4g]", v.x, v.y);
          return buf;
        } else if constexpr (std::is_same_v<T, core::Vec3>) {
          std::snprintf(buf, sizeof(buf), "[%.4g,%.4g,%.4g]", v.x, v.y, v.z);
          return buf;
        } else if constexpr (std::is_same_v<T, core::Vec4>) {
          std::snprintf(buf, sizeof(buf), "[%.4g,%.4g,%.4g,%.4g]", v.x, v.y, v.z, v.w);
          return buf;
        } else if constexpr (std::is_same_v<T, core::ColorRGBA>) {
          std::snprintf(buf, sizeof(buf), "[%.3g,%.3g,%.3g,%.3g]", static_cast<double>(v.r),
                        static_cast<double>(v.g), static_cast<double>(v.b),
                        static_cast<double>(v.a));
          return buf;
        } else if constexpr (std::is_same_v<T, std::string>) {
          return "\"" + v + "\"";
        }
      },
      val);
}

void append_evaluated_args(std::ostringstream& oss,
                           const std::vector<core::NamedEvaluatedParam>& args) {
  if (args.empty()) {
    return;
  }
  oss << " args={";
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i > 0) {
      oss << ", ";
    }
    oss << args[i].name << "=" << format_evaluated_value(args[i].value);
  }
  oss << "}";
}

}  // namespace

std::string YACutEditor::dump_plan(core::Timestamp pts, PlanDumpOptions options) const {
  if (!loaded_) {
    return "RenderPlan(<not loaded>)\n";
  }

  core::SequenceSpec spec;
  spec.timeline = std::make_shared<const core::Timeline>(content_.video_timeline());
  spec.canvas_width = content_.canvas_width;
  spec.canvas_height = content_.canvas_height;
  spec.track_modifiers = content_.track_modifiers;
  spec.clip_effects = content_.clip_effects;
  spec.generator_clips = content_.generator_clips;

  const core::EffectParamsVersion::Snapshot params_snap =
      runtime_ ? runtime_->params.acquire() : core::EffectParamsVersion::Snapshot{};
  const core::RenderPlan plan = core::build_render_plan(spec, pts, params_snap.get());

  std::set<core::AssetId> ref_media_assets;
  std::set<core::AssetId> ref_effect_packages;
  if (options.include_all_draft_assets) {
    for (const auto& [id, _] : content_.assets) {
      if (content_.effect_package_bindings.count(id) == 0U) {
        ref_media_assets.insert(id);
      }
    }
    for (const auto& [id, _] : content_.effect_package_bindings) {
      ref_effect_packages.insert(id);
    }
  }

  auto lookup_media_path = [this](core::AssetId id) -> std::string_view {
    if (const auto it = content_.assets.find(id); it != content_.assets.end()) {
      return it->second.path;
    }
    return {};
  };

  auto lookup_pkg_ref = [this](core::AssetId id) -> std::string {
    if (const auto it = content_.effect_package_bindings.find(id);
        it != content_.effect_package_bindings.end()) {
      return it->second.ref;
    }
    if (const auto it = content_.assets.find(id); it != content_.assets.end()) {
      return it->second.path;
    }
    return {};
  };

  std::ostringstream oss;
  char hdr[192];
  std::snprintf(hdr, sizeof(hdr),
                "RenderPlan(ts=%.3fs, valid=[%.3fs, %.3fs), canvas=%ux%u, nodes=%zu, root=%u, "
                "rebuilds=%llu)\n",
                static_cast<double>(plan.timeline_ts.count()) / 1e9,
                static_cast<double>(plan.valid_start.count()) / 1e9,
                static_cast<double>(plan.valid_end.count()) / 1e9, content_.canvas_width,
                content_.canvas_height, plan.nodes.size(), plan.root,
                static_cast<unsigned long long>(rebuild_count_));
  oss << hdr;

  for (const core::RenderNode& node : plan.nodes) {
    oss << "  [" << node.id << "] ";
    std::visit(
        [&](const auto& op) {
          using T = std::decay_t<decltype(op)>;
          if constexpr (std::is_same_v<T, core::ClipDecodeOp>) {
            if (op.asset_id != 0) {
              ref_media_assets.insert(op.asset_id);
            }
            oss << "ClipDecode(clip=" << op.clip_id;
            if (const auto name = id_registry_.find_clip_name(op.clip_id); name.has_value()) {
              oss << " \"" << *name << "\"";
            }
            oss << ", asset=" << op.asset_id;
            if (const auto aname = id_registry_.find_asset_name(op.asset_id); aname.has_value()) {
              oss << " \"" << *aname << "\"";
            }
            char tbuf[96];
            std::snprintf(tbuf, sizeof(tbuf), ", src_ts=%.3fs, speed=%.3g, rev=%d, overlap=%d",
                          static_cast<double>(op.source_ts.count()) / 1e9, op.speed,
                          op.reversed ? 1 : 0, op.is_overlap_transition ? 1 : 0);
            oss << tbuf;
            if (const std::string_view p = lookup_media_path(op.asset_id); !p.empty()) {
              oss << ", path=\"" << p << "\"";
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, core::ImageLoadOp>) {
            if (op.asset_id != 0) {
              ref_media_assets.insert(op.asset_id);
            }
            oss << "ImageLoad(clip=" << op.clip_id;
            if (const auto name = id_registry_.find_clip_name(op.clip_id); name.has_value()) {
              oss << " \"" << *name << "\"";
            }
            oss << ", asset=" << op.asset_id;
            if (const std::string_view p = lookup_media_path(op.asset_id); !p.empty()) {
              oss << ", path=\"" << p << "\"";
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, core::TextRenderOp>) {
            oss << "TextRender(clip=" << op.clip_id;
            if (const auto name = id_registry_.find_clip_name(op.clip_id); name.has_value()) {
              oss << " \"" << *name << "\"";
            }
            oss << ", out=" << static_cast<unsigned>(op.output_count) << ")";
          } else if constexpr (std::is_same_v<T, core::GeneratorOp>) {
            if (op.asset_id != 0) {
              if (content_.effect_package_bindings.count(op.asset_id) > 0U) {
                ref_effect_packages.insert(op.asset_id);
              } else {
                ref_media_assets.insert(op.asset_id);
              }
            }
            oss << "Generator(clip=" << op.clip_id;
            if (const auto name = id_registry_.find_clip_name(op.clip_id); name.has_value()) {
              oss << " \"" << *name << "\"";
            }
            oss << ", asset=" << op.asset_id;
            if (const auto aname = id_registry_.find_asset_name(op.asset_id); aname.has_value()) {
              oss << " \"" << *aname << "\"";
            }
            char gbuf[128];
            std::snprintf(gbuf, sizeof(gbuf), ", sizing=%s, raster_scale=%.3g, out=%u",
                          op.sizing_mode == core::LayerSizingMode::native_size ? "native_size"
                                                                               : "fit_canvas",
                          op.raster_scale, static_cast<unsigned>(op.output_count));
            oss << gbuf;
            if (options.include_evaluated_args) {
              append_evaluated_args(oss, op.evaluated_args);
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, core::ColorNormalizeOp>) {
            oss << "ColorNorm(clip=" << op.clip_id << ", asset=" << op.asset_id << ")";
          } else if constexpr (std::is_same_v<T, core::EffectOp>) {
            if (op.package_asset_id != 0) {
              ref_effect_packages.insert(op.package_asset_id);
            }
            oss << "Effect(" << op.kind << ", fx=" << op.instance_id;
            if (const auto fname = id_registry_.find_effect_name(op.instance_id);
                fname.has_value()) {
              oss << " \"" << *fname << "\"";
            }
            if (!op.builtin_name.empty()) {
              oss << ", builtin=\"" << op.builtin_name << "\"";
              if (op.lut_asset_id != 0) {
                oss << ", lut=" << op.lut_asset_id;
              }
            } else {
              oss << ", pkg=" << op.package_asset_id;
              if (const std::string pref = lookup_pkg_ref(op.package_asset_id); !pref.empty()) {
                oss << " \"" << pref << "\"";
              }
            }
            char ebuf[96];
            std::snprintf(ebuf, sizeof(ebuf), ", progress=%.3f, bypass=%d",
                          static_cast<double>(op.progress), op.bypass ? 1 : 0);
            oss << ebuf;
            if (options.include_evaluated_args) {
              append_evaluated_args(oss, op.evaluated_args);
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, core::TransitionOp>) {
            if (op.package_asset_id != 0) {
              ref_effect_packages.insert(op.package_asset_id);
            }
            char tbuf[96];
            std::snprintf(tbuf, sizeof(tbuf), "Transition(%s, progress=%.3f, dur=%.3fs",
                          op.mode.c_str(), static_cast<double>(op.progress), op.duration_sec);
            oss << tbuf;
            if (op.instance_id != 0) {
              oss << ", fx=" << op.instance_id;
              if (const auto fname = id_registry_.find_effect_name(op.instance_id);
                  fname.has_value()) {
                oss << " \"" << *fname << "\"";
              }
            }
            if (op.package_asset_id != 0) {
              oss << ", pkg=" << op.package_asset_id;
              if (const std::string pref = lookup_pkg_ref(op.package_asset_id); !pref.empty()) {
                oss << " \"" << pref << "\"";
              }
            }
            oss << ", bypass=" << (op.bypass ? 1 : 0);
            if (options.include_evaluated_args) {
              append_evaluated_args(oss, op.evaluated_args);
            }
            oss << ")";
          } else if constexpr (std::is_same_v<T, core::MaskApplyOp>) {
            oss << "MaskApply(mode=" << core::mask_mode_name(op.mode) << ", " << op.canvas_width
                << "x" << op.canvas_height << ")";
          } else if constexpr (std::is_same_v<T, core::CompositorOp>) {
            oss << "Compositor(" << op.canvas_width << "x" << op.canvas_height
                << ", layers=" << op.layers.size() << ")";
          }
        },
        node.op);

    if (!node.inputs.empty()) {
      oss << " <- [";
      for (std::size_t i = 0; i < node.inputs.size(); ++i) {
        if (i > 0) {
          oss << ", ";
        }
        oss << node.inputs[i].node << ":" << static_cast<unsigned>(node.inputs[i].port);
      }
      oss << "]";
    }
    oss << "\n";
  }

  oss << "Referenced Media Assets (" << ref_media_assets.size() << "):\n";
  for (const core::AssetId id : ref_media_assets) {
    oss << "  asset=" << id;
    if (const auto name = id_registry_.find_asset_name(id); name.has_value()) {
      oss << " name=\"" << *name << "\"";
    }
    if (const std::string_view p = lookup_media_path(id); !p.empty()) {
      oss << " path=\"" << p << "\"";
    } else {
      oss << " path=<missing>";
    }
    if (const auto idt_it = content_.asset_idts.find(id); idt_it != content_.asset_idts.end()) {
      if (!idt_it->second.lut_path.empty()) {
        oss << " idt_lut=\"" << idt_it->second.lut_path << "\"";
      }
      if (idt_it->second.color_override.has_value()) {
        oss << " color_override=yes";
      }
    }
    oss << "\n";
  }

  oss << "Referenced Effect Packages (" << ref_effect_packages.size() << "):\n";
  for (const core::AssetId id : ref_effect_packages) {
    oss << "  asset=" << id;
    const auto bit = content_.effect_package_bindings.find(id);
    const bool is_logical = (bit != content_.effect_package_bindings.end() && bit->second.is_logical_id);
    const std::string ref = lookup_pkg_ref(id);
    oss << (is_logical ? " [logical]" : " [file]");
    if (const auto name = id_registry_.find_asset_name(id); name.has_value()) {
      oss << " name=\"" << *name << "\"";
    }
    oss << " ref=\"" << ref << "\"";

    std::shared_ptr<const effect::EffectPackage> pkg;
    if (runtime_ && runtime_->effect_packages && !ref.empty()) {
      pkg = runtime_->effect_packages->find_by_id(ref);
      if (!pkg && !is_logical) {
        if (auto loaded = runtime_->effect_packages->load_from_path(ref)) {
          pkg = std::move(loaded.value());
        }
      }
    }
    if (pkg) {
      oss << " status=loaded id=\"" << pkg->manifest.id << "\" v" << pkg->manifest.version
          << " kind=" << effect_kind_label(pkg->manifest.kind);
      if (!pkg->sha256.empty()) {
        oss << " sha256=" << pkg->sha256.substr(0, std::min<std::size_t>(12U, pkg->sha256.size()));
      }
      if (pkg->manifest.script.has_value()) {
        oss << " script=\"" << pkg->manifest.script->entry << "\"";
      }
    } else {
      oss << " status=missing";
    }
    oss << "\n";
  }

  return oss.str();
}

std::string YACutEditor::dump_plan(core::Timestamp pts) const {
  return dump_plan(pts, PlanDumpOptions{});
}

std::string YACutEditor::dump_plan(PlanDumpOptions options) const {
  const core::Timestamp pts =
      player_ ? player_->snapshot().playhead : std::chrono::nanoseconds::zero();
  return dump_plan(pts, options);
}

std::string YACutEditor::dump_plan() const { return dump_plan(PlanDumpOptions{}); }

bool YACutEditor::using_gpu_renderer() const noexcept {
  return renderer_ != nullptr && renderer_->color_convert_renderer() != nullptr;
}

void YACutEditor::ensure_renderer() {
  if (renderer_) {
    return;
  }
  auto try_create = [this](std::string_view name) -> std::shared_ptr<hal::IRenderer> {
    Expected<std::unique_ptr<core::Backend>> created =
        runtime_->backends.create(core::BackendKind::renderer, name);
    if (!created || !created.value()) {
      return nullptr;
    }
    auto* backend = dynamic_cast<hal::RendererBackend*>(created.value().get());
    if (backend == nullptr) {
      return nullptr;
    }
    return backend->take_renderer();
  };

  if (!config_.preferred_renderer.empty()) {
    renderer_ = try_create(config_.preferred_renderer);
  }
  if (!renderer_ && config_.prefer_gpu) {
    for (const core::BackendInfo& info :
         runtime_->backends.available(core::BackendKind::renderer)) {
      if (!config_.preferred_renderer.empty() && info.name == config_.preferred_renderer) {
        continue;
      }
      renderer_ = try_create(info.name);
      if (renderer_) {
        break;
      }
    }
  }
  if (!renderer_) {
    renderer_ = std::make_shared<platform::common::DesktopCpuRenderer>();
  }
}

Status YACutEditor::ensure_shared_pipeline(bool need_audio) {
  ensure_renderer();

  const bool has_audio_clips = !content_.audio_timeline().clips().empty();
  const bool want_audio = need_audio || has_audio_clips;

  if (shared_pipeline_ && want_audio && !shared_pipeline_has_audio_) {
    // 之前以无音频方式构建管线，但新形态需要音频管线：先拆旧管线释放缓存纹理，再清理渲染器纹理池。
    shared_pipeline_->shutdown();
    shared_pipeline_.reset();
    if (renderer_) {
      renderer_->reset_pools();
    }
    shared_pipeline_has_audio_ = false;
  }

  if (!shared_pipeline_) {
    shared_pipeline_ = std::make_shared<EditorPipeline>(*runtime_, *renderer_, nullptr, want_audio,
                                                  AudioPipelineConfig{}, renderer_);
    shared_pipeline_has_audio_ = want_audio;
    if (!shared_pipeline_->compile(content_).ok()) {
      shared_pipeline_->shutdown();
      shared_pipeline_.reset();
      shared_pipeline_has_audio_ = false;
      return ErrorCode::invalid_argument;
    }
  }
  return {};
}

Status YACutEditor::attach_player_impl(const std::shared_ptr<hal::VideoSurface>& surface,
                                           std::shared_ptr<hal::IAudioOutput> audio_output,
                                           PlayerConfig config, bool restore_bookmark) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  const core::RationalFps target_fps = config.fps.value_or(config_.fps);
  if (!surface || target_ != EditorTarget::none || !target_fps.valid()) {
    return ErrorCode::invalid_argument;
  }

  runtime_->fps = target_fps;
  surface->set_fill_mode(config.fill_mode);

  const bool need_audio = (audio_output != nullptr);
  if (const Status graph_ok = ensure_shared_pipeline(need_audio); !graph_ok.ok()) {
    return graph_ok;
  }

  if (config.preview_scale > 0.0F && config.preview_scale < 0.999F &&
      content_.canvas_width >= 2U && content_.canvas_height >= 2U) {
    const double s = std::clamp(static_cast<double>(config.preview_scale), 0.125, 1.0);
    auto even_round = [](double v) -> std::uint32_t {
      const auto n = static_cast<std::uint32_t>(std::llround(std::max(2.0, v)));
      return std::max<std::uint32_t>(2U, (n + 1U) & ~1U);
    };
    const std::uint32_t pw = std::min(content_.canvas_width, even_round(content_.canvas_width * s));
    const std::uint32_t ph =
        std::min(content_.canvas_height, even_round(content_.canvas_height * s));
    shared_pipeline_->video().set_render_resolution_override(pw, ph);
  } else {
    shared_pipeline_->video().set_render_resolution_override(0U, 0U);
  }

  const bool direct_gpu = surface->attach_renderer(renderer_);
  if (direct_gpu && runtime_->color_backend != nullptr) {
    auto preview_odt_lut = runtime_->color_backend->bake_output_lut(
        runtime_->working_primaries, surface->display_color_space());
    surface->set_output_color_lut(std::move(preview_odt_lut));
  } else {
    surface->set_output_color_lut(nullptr);
  }
  std::shared_ptr<hal::IAudioOutput> remembered_audio = audio_output;
  const Status activated =
      player_->activate(runtime_, surface, content_, shared_pipeline_, std::move(audio_output),
                        config_.drain_timeout, config_.refresh_timeout, direct_gpu,
                        config.allow_silent_audio_fallback);
  if (!activated.ok()) {
    surface->set_output_color_lut(nullptr);
    surface->detach_renderer();
    return activated;
  }
  target_ = EditorTarget::player;
  last_audio_output_ = std::move(remembered_audio);
  last_player_config_ = config;
  has_last_player_config_ = true;
  suspend_level_.reset();
  if (!restore_bookmark) {
    was_playing_before_suspend_ = false;
  }

  if (restore_bookmark && has_preview_bookmark_) {
    // 即使原书签在 0ms，也必须显式 seek 复位经 Exporter/Grabber 移动过的共享源游标并刷新首帧。
    const std::chrono::nanoseconds clamped =
        std::clamp(preview_bookmark_playhead_, std::chrono::nanoseconds::zero(), content_.duration);
    static_cast<void>(player_->seek(clamped));
  }
  return {};
}

Status YACutEditor::attach_surface(const std::shared_ptr<hal::VideoSurface>& surface,
                                       std::shared_ptr<hal::IAudioOutput> audio_output,
                                       PlayerConfig config) {
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  return attach_player_impl(surface, std::move(audio_output), config,
                            /*restore_bookmark=*/false);
}

std::string YACutEditor::compute_draft_context_hash() const {
  std::vector<detail::RegisteredPackageFingerprintEntry> pkgs;
  pkgs.reserve(registered_effect_packages_.size());
  for (const auto& [pkg_id, local_path] : registered_effect_packages_) {
    detail::RegisteredPackageFingerprintEntry entry;
    entry.id = pkg_id;
    entry.local_path = local_path;
    if (runtime_ && runtime_->effect_packages) {
      if (const auto loaded_pkg = runtime_->effect_packages->find_by_id(pkg_id)) {
        entry.sha256 = loaded_pkg->sha256;
      }
    }
    pkgs.push_back(std::move(entry));
  }

  detail::DraftContextFingerprintInput input;
  input.document = loaded_ ? &document_ : nullptr;
  input.working_precision = static_cast<std::uint8_t>(config_.working_precision);
  input.working_color_space = static_cast<std::uint8_t>(config_.working_color_space);
  input.color_management = &config_.color_management;
  input.resource_root = config_.resource_root;
  input.registered_effect_packages = pkgs;
  return detail::compute_draft_context_hash(input);
}

std::vector<std::string> YACutEditor::collect_extra_external_paths() const {
  std::vector<std::string> paths;
  if (!config_.color_management.ocio_config_path.empty()) {
    paths.push_back(config_.color_management.ocio_config_path);
  }
  if (!config_.color_management.creative_lut_cube_path.empty()) {
    paths.push_back(config_.color_management.creative_lut_cube_path);
  }
  for (const auto& [pkg_id, local_path] : registered_effect_packages_) {
    (void)pkg_id;
    if (!local_path.empty()) {
      paths.push_back(local_path);
    }
  }
  return paths;
}

Status YACutEditor::attach_exporter(ExportConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none) {
    return ErrorCode::invalid_argument;
  }
  if (config.video.enabled) {
    const core::RationalFps target_fps = config.video.fps.value_or(config_.fps);
    if (!target_fps.valid()) {
      return ErrorCode::invalid_argument;
    }
    config.video.fps = target_fps;
    runtime_->fps = target_fps;
  }

  const bool need_audio = config.audio.enabled && !content_.audio_timeline().clips().empty();
  if (const Status graph_ok = ensure_shared_pipeline(need_audio); !graph_ok.ok()) {
    return graph_ok;
  }

  ++retarget_epoch_;
  ExportConfig stored_cfg = config;
  std::string draft_context_hash = compute_draft_context_hash();
  std::vector<std::string> extra_external_paths = collect_extra_external_paths();
  const Status activated = exporter_->activate(
      runtime_, shared_pipeline_, content_, std::move(config), retarget_epoch_,
      std::move(draft_context_hash), std::move(extra_external_paths));
  if (!activated.ok()) {
    return activated;
  }
  active_exporter_config_ = std::move(stored_cfg);
  target_ = EditorTarget::exporter;
  return {};
}

Status YACutEditor::attach_grabber(GrabberConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none) {
    return ErrorCode::invalid_argument;
  }

  if (const Status graph_ok = ensure_shared_pipeline(/*need_audio=*/false); !graph_ok.ok()) {
    return graph_ok;
  }

  ++retarget_epoch_;
  const Status activated =
      grabber_->activate(runtime_, shared_pipeline_, content_, std::move(config), retarget_epoch_);
  if (!activated.ok()) {
    return activated;
  }
  target_ = EditorTarget::grabber;
  return {};
}

Status YACutEditor::detach_target() {
  if (target_ == EditorTarget::none) {
    return {};
  }
  if (target_ == EditorTarget::player) {
    preview_bookmark_playhead_ = player_->snapshot().playhead;
    has_preview_bookmark_ = true;
    // 热卸下：仅排空播控、卸下预览汇点并解绑 Surface 呈现资源；100% 保留热 shared_pipeline_ 与离屏 renderer_。
    const Status st = player_->shutdown(/*preserve_shared_pipeline=*/true);
    if (st.error() == ErrorCode::timeout) {
      // 在途协程转交后台收尸线程：隔离本侧共享管线与渲染器句柄。
      shared_pipeline_.reset();
      renderer_.reset();
      shared_pipeline_has_audio_ = false;
    }
    target_ = EditorTarget::none;
    return st;
  }
  if (target_ == EditorTarget::grabber) {
    const Status st = grabber_->deactivate();
    if (!st.ok()) {
      return st;
    }
    target_ = EditorTarget::none;
    return {};
  }
  // EditorTarget::exporter
  const Status st = exporter_->deactivate();
  if (!st.ok()) {
    return st;
  }
  active_exporter_config_.reset();
  target_ = EditorTarget::none;
  return {};
}

Status YACutEditor::release_resources() {
  Status status{};
  if (target_ == EditorTarget::player) {
    status = player_->shutdown(/*preserve_shared_pipeline=*/false);
    target_ = EditorTarget::none;
  } else if (target_ == EditorTarget::exporter) {
    if (exporter_->running()) {
      static_cast<void>(exporter_->cancel());
    }
    status = exporter_->deactivate();
    target_ = EditorTarget::none;
  } else if (target_ == EditorTarget::grabber) {
    status = grabber_->deactivate();
    target_ = EditorTarget::none;
  }
  if (status.error() == ErrorCode::timeout) {
    // 在途协程已转交后台收尸线程：绝不在调用线程强拆共享管线或重置渲染器，仅交出本侧引用。
    shared_pipeline_.reset();
    renderer_.reset();
    last_audio_output_.reset();
    if (runtime_events_) {
      runtime_events_->device_lost_pending.store(false, std::memory_order_release);
    }
    shared_pipeline_has_audio_ = false;
    return status;
  }
  // 先拆共享管线，使管线内缓存（如 OpContext 图片纹理缓存）先把纹理句柄归还给存活的渲染器池，
  // 随后再清理并释放离屏渲染器。
  if (shared_pipeline_) {
    shared_pipeline_->shutdown();
    shared_pipeline_.reset();
  }
  if (renderer_) {
    renderer_->reset_pools();
    renderer_.reset();
  }
  last_audio_output_.reset();
  if (runtime_events_) {
    runtime_events_->device_lost_pending.store(false, std::memory_order_release);
  }
  shared_pipeline_has_audio_ = false;
  return status;
}

Status YACutEditor::detach_surface() {
  if (target_ != EditorTarget::player) {
    return {};
  }
  return release_resources();
}

Status YACutEditor::suspend(SuspendLevel level) {
  if (level == SuspendLevel::light) {
    if (suspend_level_.has_value() && target_ == EditorTarget::none) {
      if (*suspend_level_ == SuspendLevel::light) {
        trim_memory();
      }
      return {};
    }
    if (target_ == EditorTarget::player) {
      was_playing_before_suspend_ =
          (player_->snapshot().state == core::TransportState::playing) ||
          player_->paused_by_runtime_error();
    }
    const Status st = detach_target();
    if (!st.ok() && st.error() != ErrorCode::timeout) {
      return st;
    }
    trim_memory();
    suspend_level_ = SuspendLevel::light;
    return st;
  }

  // SuspendLevel::deep
  if (suspend_level_.has_value() && *suspend_level_ == SuspendLevel::deep &&
      target_ == EditorTarget::none && !shared_pipeline_ && !renderer_) {
    last_audio_output_.reset();
    return {};
  }
  if (target_ == EditorTarget::player) {
    preview_bookmark_playhead_ = player_->snapshot().playhead;
    has_preview_bookmark_ = true;
    was_playing_before_suspend_ =
        (player_->snapshot().state == core::TransportState::playing) ||
        player_->paused_by_runtime_error();
  }
  const Status st = release_resources();
  suspend_level_ = SuspendLevel::deep;
  return st;
}

Status YACutEditor::resume_player(const std::shared_ptr<hal::VideoSurface>& surface,
                                  std::shared_ptr<hal::IAudioOutput> audio_output,
                                  PlayerConfig config, bool resume_playback_if_was_playing) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }

  const bool was_deep_suspended =
      suspend_level_.has_value() && *suspend_level_ == SuspendLevel::deep;
  const bool need_device_rebuild =
      runtime_events_ && runtime_events_->device_lost_pending.load(std::memory_order_acquire);

  std::shared_ptr<hal::IAudioOutput> effective_audio =
      audio_output ? std::move(audio_output)
                   : (was_deep_suspended ? nullptr : last_audio_output_);
  const PlayerConfig effective_config =
      (has_last_player_config_ && is_default_player_config(config)) ? last_player_config_ : config;

  if (need_device_rebuild) {
    if (target_ == EditorTarget::player) {
      preview_bookmark_playhead_ = player_->snapshot().playhead;
      has_preview_bookmark_ = true;
      was_playing_before_suspend_ =
          (player_->snapshot().state == core::TransportState::playing) ||
          player_->paused_by_runtime_error();
    }
    const Status released = release_resources();
    if (!released.ok() && released.error() != ErrorCode::timeout) {
      return released;
    }
  } else if (target_ != EditorTarget::none) {
    if (target_ == EditorTarget::player) {
      was_playing_before_suspend_ =
          (player_->snapshot().state == core::TransportState::playing) ||
          player_->paused_by_runtime_error();
    }
    const Status detached = detach_target();
    if (!detached.ok() && detached.error() != ErrorCode::timeout) {
      return detached;
    }
  }

  const bool should_resume_play = was_playing_before_suspend_ && resume_playback_if_was_playing;
  const Status attached =
      attach_player_impl(surface, std::move(effective_audio), effective_config,
                         /*restore_bookmark=*/true);
  if (!attached.ok()) {
    return attached;
  }
  was_playing_before_suspend_ = false;
  if (runtime_events_) {
    runtime_events_->device_lost_pending.store(false, std::memory_order_release);
  }
  if (should_resume_play && content_.duration > std::chrono::nanoseconds::zero()) {
    return player_->play();
  }
  return {};
}

Status YACutEditor::replace_surface(const std::shared_ptr<hal::VideoSurface>& new_surface) {
  if (new_surface == nullptr) {
    return suspend(SuspendLevel::light);
  }
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  return resume_player(new_surface, nullptr, PlayerConfig{},
                       /*resume_playback_if_was_playing=*/true);
}

void YACutEditor::trim_memory() noexcept {
  if (shared_pipeline_) {
    shared_pipeline_->trim_caches();
  } else if (renderer_) {
    EffectGpuCache::trim_for_renderer(renderer_.get());
    renderer_->trim_caches();
  }
}

void YACutEditor::set_runtime_event_callback(RuntimeEventCallback callback) {
  if (runtime_events_) {
    runtime_events_->set_callback(std::move(callback));
  }
}

Status YACutEditor::retarget_to_exporter(ExportConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_exporter(std::move(config));
}

Status YACutEditor::retarget_to_grabber(GrabberConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_grabber(std::move(config));
}

Status YACutEditor::retarget_to_player(const std::shared_ptr<hal::VideoSurface>& surface,
                                           std::shared_ptr<hal::IAudioOutput> audio_output,
                                           PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_player_impl(surface, std::move(audio_output), config,
                            /*restore_bookmark=*/true);
}

}  // namespace yacut::editor
