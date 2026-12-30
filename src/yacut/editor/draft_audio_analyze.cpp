// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/draft_audio_analyze.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/core/runtime/audio_sink.hpp"
#include "yacut/core/runtime/cancel_view.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"
#include "yacut/editor/audio_pipeline.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/streaming_audio_analyzer.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

constexpr float kMinDb = -120.0F;
constexpr double kMinLinear = 1.0e-6;
constexpr float kClippingRiskDb = -0.3F;
constexpr float kSilentGapDb = -60.0F;
constexpr std::int64_t kOfflineChunkFrames = 2048;
constexpr std::int64_t kDefaultEdgeMarginMs = 500;

float linear_to_db(double linear) noexcept {
  if (!std::isfinite(linear) || linear <= kMinLinear) {
    return kMinDb;
  }
  return std::max(kMinDb, static_cast<float>(20.0 * std::log10(linear)));
}

std::int64_t ns_to_ms(std::chrono::nanoseconds ns) noexcept {
  return static_cast<std::int64_t>(std::llround(static_cast<double>(ns.count()) / 1'000'000.0));
}

struct PcmLevelStats {
  float rms_db = kMinDb;
  float peak_db = kMinDb;
};

PcmLevelStats measure_pcm_levels(std::span<const float> interleaved) noexcept {
  if (interleaved.empty()) {
    return {};
  }
  double sum_sq = 0.0;
  double peak = 0.0;
  for (float raw : interleaved) {
    const float x = detail::sanitize_audio_sample(raw);
    const double abs_x = std::fabs(static_cast<double>(x));
    if (abs_x > peak) {
      peak = abs_x;
    }
    sum_sq += static_cast<double>(x) * static_cast<double>(x);
  }
  const double rms = std::sqrt(sum_sq / static_cast<double>(interleaved.size()));
  return PcmLevelStats{linear_to_db(rms), linear_to_db(peak)};
}

class LocalFileAssetOpener final : public draft::AssetOpener {
 public:
  Status open(std::string_view /*asset_id*/, std::string_view path) override {
    if (path.empty()) {
      return ErrorCode::container_open_failed;
    }
    std::error_code ec;
    const std::filesystem::path fs_path = core::utf8_to_path(path);
    return (std::filesystem::exists(fs_path, ec) && !ec) ? Status{}
                                                         : Status(ErrorCode::container_open_failed);
  }
};

struct LoadedAudioDraft {
  EditorContent content;
  std::shared_ptr<core::EffectParams> effect_params;
  std::unordered_map<core::TrackId, std::string> track_names;
  std::unordered_map<core::ClipId, std::string> clip_names;
  std::unordered_map<core::AssetId, std::string> asset_names;
};

Expected<LoadedAudioDraft> load_draft_for_audio(std::string_view draft_path,
                                                std::string_view resource_root) {
  const std::filesystem::path draft_fs_path = core::utf8_to_path(draft_path);
  std::ifstream in(draft_fs_path, std::ios::binary);
  if (!in.is_open()) {
    return ErrorCode::container_open_failed;
  }
  std::string json_text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (json_text.empty()) {
    return ErrorCode::invalid_argument;
  }

  std::string effective_root(resource_root);
  if (effective_root.empty()) {
    effective_root = core::path_to_utf8(draft_fs_path.parent_path());
  }

  draft::PathResolver paths(std::move(effective_root));
  LocalFileAssetOpener opener;
  draft::DraftIdRegistry id_registry;
  Expected<draft::LoadResult> loaded =
      draft::load_draft(json_text, paths, opener, &id_registry);
  if (!loaded) {
    return loaded.error();
  }

  draft::LoadResult& res = loaded.value();
  LoadedAudioDraft out;
  out.content.timeline = std::move(res.timeline);
  out.content.assets.reserve(res.asset_paths.size());
  for (auto& [asset_id, path] : res.asset_paths) {
    out.content.assets.emplace(asset_id, AssetEntry{std::move(path)});
  }
  out.content.track_kinds.reserve(res.track_kinds.size());
  for (const auto& [track, kind] : res.track_kinds) {
    if (kind == draft::TrackKind::subtitle) {
      continue;
    }
    out.content.track_kinds.emplace(
        track, kind == draft::TrackKind::audio ? TrackKind::audio : TrackKind::video);
  }
  out.content.canvas_width = res.canvas_width;
  out.content.canvas_height = res.canvas_height;
  out.content.duration = out.content.timeline.duration();
  out.effect_params = std::make_shared<core::EffectParams>(std::move(res.effect_params));

  if (res.document.topology) {
    for (const draft::DraftTrack& tr : res.document.topology->tracks) {
      const auto tid = id_registry.find_track(draft::DraftIdRegistry::make_track_key({}, tr.id));
      if (tid.has_value()) {
        out.track_names.emplace(*tid, tr.id);
      }
      for (const draft::DraftClip& cl : tr.clips) {
        const auto cid =
            id_registry.find_clip(draft::DraftIdRegistry::make_clip_key({}, tr.id, cl.id));
        if (cid.has_value()) {
          out.clip_names.emplace(*cid, cl.id);
        }
      }
    }
  }
  for (const auto& [draft_asset_id, aid] : res.assets) {
    out.asset_names.emplace(aid, draft_asset_id);
  }
  return out;
}

class CaptureAudioCommitter final : public core::IAudioCommitter {
 public:
  void clear() { pcm_.clear(); }

  Status commit(const core::AudioRequest& /*request*/, std::span<const float> interleaved_pcm,
                std::size_t /*frames*/) override {
    pcm_.insert(pcm_.end(), interleaved_pcm.begin(), interleaved_pcm.end());
    return {};
  }

  std::span<const float> pcm() const noexcept { return pcm_; }

 private:
  std::vector<float> pcm_;
};

class StreamingAnalysisCommitter final : public core::IAudioCommitter {
 public:
  explicit StreamingAnalysisCommitter(detail::StreamingAudioAnalyzer& analyzer)
      : analyzer_(analyzer) {}

  Status commit(const core::AudioRequest& /*request*/, std::span<const float> interleaved_pcm,
                std::size_t frames) override {
    if (frames > 0U && !interleaved_pcm.empty()) {
      analyzer_.process_interleaved(interleaved_pcm, frames);
    }
    return {};
  }

 private:
  detail::StreamingAudioAnalyzer& analyzer_;
};

float compute_fade_gain(const core::Clip& clip, const core::EffectParams* params,
                        std::chrono::nanoseconds t_ns) noexcept {
  std::int64_t fade_in_ns = clip.fade_in.count();
  std::int64_t fade_out_ns = clip.fade_out.count();
  if (params != nullptr) {
    if (const auto* ca = params->find_clip_audio(clip.track, clip.id); ca != nullptr) {
      fade_in_ns = ca->fade_in_ms > 0 ? ca->fade_in_ms * 1'000'000LL : 0LL;
      fade_out_ns = ca->fade_out_ms > 0 ? ca->fade_out_ms * 1'000'000LL : 0LL;
    }
  }
  float gain = 1.0F;
  if (fade_in_ns > 0) {
    const std::int64_t from_start = t_ns.count() - clip.timeline_start.count();
    if (from_start < fade_in_ns) {
      gain *= std::clamp(static_cast<float>(from_start) / static_cast<float>(fade_in_ns), 0.0F,
                         1.0F);
    }
  }
  if (fade_out_ns > 0) {
    const std::int64_t to_end = core::clip_end(clip).count() - t_ns.count();
    if (to_end < fade_out_ns) {
      gain *= std::clamp(static_cast<float>(to_end) / static_cast<float>(fade_out_ns), 0.0F, 1.0F);
    }
  }
  return gain;
}

std::vector<std::int64_t> extract_video_cuts_ms(const EditorContent& content,
                                                std::int64_t duration_ms) {
  std::vector<std::int64_t> cuts;
  for (const core::Clip& clip : content.timeline.clips()) {
    if (content.track_kind(clip.track) != TrackKind::video) {
      continue;
    }
    const std::int64_t start_ms = ns_to_ms(clip.timeline_start);
    const std::int64_t end_ms = ns_to_ms(core::clip_end(clip));
    if (start_ms > 0 && start_ms < duration_ms) {
      cuts.push_back(start_ms);
    }
    if (end_ms > 0 && end_ms < duration_ms) {
      cuts.push_back(end_ms);
    }
  }
  std::sort(cuts.begin(), cuts.end());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
  return cuts;
}

std::vector<SilenceSegment> extract_unexpected_silences(const EditorContent& content,
                                                        const core::EffectParams* params,
                                                        const std::vector<SilenceSegment>& silences,
                                                        std::int64_t duration_ms) {
  std::int64_t leading_margin_ms = kDefaultEdgeMarginMs;
  std::int64_t trailing_margin_ms = kDefaultEdgeMarginMs;

  for (const core::Clip& clip : content.timeline.clips()) {
    if (clip.offline || clip.is_image || clip.is_text || clip.is_generator) {
      continue;
    }
    std::int64_t fade_in_ms = ns_to_ms(clip.fade_in);
    std::int64_t fade_out_ms = ns_to_ms(clip.fade_out);
    if (params != nullptr) {
      if (const auto* ca = params->find_clip_audio(clip.track, clip.id); ca != nullptr) {
        fade_in_ms = std::max<std::int64_t>(0, ca->fade_in_ms);
        fade_out_ms = std::max<std::int64_t>(0, ca->fade_out_ms);
      }
    }
    const std::int64_t start_ms = ns_to_ms(clip.timeline_start);
    const std::int64_t end_ms = ns_to_ms(core::clip_end(clip));
    if (start_ms <= kDefaultEdgeMarginMs) {
      leading_margin_ms = std::max(leading_margin_ms, start_ms + fade_in_ms);
    }
    if (duration_ms > 0 && end_ms >= duration_ms - kDefaultEdgeMarginMs) {
      trailing_margin_ms =
          std::max(trailing_margin_ms, std::max<std::int64_t>(0, duration_ms - end_ms) + fade_out_ms);
    }
  }

  std::vector<SilenceSegment> unexpected;
  for (const SilenceSegment& seg : silences) {
    if (seg.start_ms <= leading_margin_ms) {
      continue;
    }
    if (duration_ms > 0 && seg.end_ms >= duration_ms - trailing_margin_ms) {
      continue;
    }
    unexpected.push_back(seg);
  }
  return unexpected;
}

}  // namespace

Expected<std::vector<DraftAudioMomentSnapshot>> inspect_draft_audio_at(
    std::string_view draft_path, std::string_view resource_root,
    const std::vector<std::int64_t>& timestamps_ms, std::uint32_t window_ms) {
  if (draft_path.empty() || window_ms == 0U) {
    return ErrorCode::invalid_argument;
  }

  Expected<LoadedAudioDraft> loaded = load_draft_for_audio(draft_path, resource_root);
  if (!loaded) {
    return loaded.error();
  }
  const LoadedAudioDraft& draft_data = loaded.value();

  EditorRuntime runtime;
  runtime.params.publish(draft_data.effect_params);

  CaptureAudioCommitter committer;
  AudioPipelineConfig pipe_cfg;
  pipe_cfg.output_format = core::AudioFormat{48000U, 2U};
  AudioPipeline pipeline(runtime, committer, pipe_cfg);
  const AudioCompileResult compiled = pipeline.compile(draft_data.content);
  if (!compiled.ok()) {
    return compiled.status.error();
  }

  const core::AudioFormat afmt = pipeline.format();
  const std::int64_t window_frames = std::max<std::int64_t>(
      1, core::time_to_sample(std::chrono::milliseconds(window_ms), afmt.sample_rate));
  const core::CancelView cancel{};
  const core::EffectParams* params = draft_data.effect_params.get();
  const std::int64_t duration_ms = ns_to_ms(draft_data.content.duration);

  std::vector<DraftAudioMomentSnapshot> snapshots;
  snapshots.reserve(timestamps_ms.size());
  std::uint64_t epoch = 1U;

  for (std::int64_t t_ms : timestamps_ms) {
    DraftAudioMomentSnapshot snap;
    snap.timestamp_ms = t_ms;
    snap.window_ms = window_ms;

    if (t_ms < 0 || (duration_ms > 0 && t_ms >= duration_ms)) {
      snapshots.push_back(std::move(snap));
      continue;
    }

    const std::chrono::nanoseconds start_ts = std::chrono::milliseconds(t_ms);
    const std::chrono::nanoseconds end_ts = start_ts + std::chrono::milliseconds(window_ms);
    const std::int64_t start_sample = core::time_to_sample(start_ts, afmt.sample_rate);
    const core::SampleRange range{start_sample, window_frames};

    // 1. 复用真实离线 AudioPipeline 渲染该窗口的完整混音。
    if (const Status pos = pipeline.position_sources(++epoch, start_ts); !pos.ok()) {
      return pos.error();
    }
    const core::AudioRequest full_req =
        pipeline.make_request(range, epoch, cancel, 1.0, 1.0F, false);
    committer.clear();
    const core::AudioResult full_res = core::sync_wait(pipeline.execute(full_req));
    if (!full_res.ok()) {
      return ErrorCode::audio_failed;
    }
    const PcmLevelStats mix_levels = measure_pcm_levels(committer.pcm());
    snap.mix_rms_db = mix_levels.rms_db;
    snap.mix_peak_db = mix_levels.peak_db;

    // 2. 枚举窗口内所有活动音频/伴音片段，并通过同一 AudioPipeline 独奏测算逐轨 RMS/Peak。
    bool has_audible_track = false;
    for (const core::Clip& clip : draft_data.content.timeline.clips()) {
      if (clip.offline || clip.is_image || clip.is_text || clip.is_generator) {
        continue;
      }
      const std::chrono::nanoseconds clip_start = clip.timeline_start;
      const std::chrono::nanoseconds clip_end = core::clip_end(clip);
      if (clip_end <= start_ts || clip_start >= end_ts) {
        continue;
      }

      const std::chrono::nanoseconds eval_ts = std::clamp(start_ts, clip_start, clip_end);
      const double t_ms_d = static_cast<double>(eval_ts.count()) / 1'000'000.0;
      const double local_ms_d = static_cast<double>((eval_ts - clip_start).count()) / 1'000'000.0;

      const core::AnimatedTrackAudioParams* tp =
          (params != nullptr) ? params->find_track_audio(clip.track) : nullptr;
      const core::AnimatedClipAudioParams* cp =
          (params != nullptr) ? params->find_clip_audio(clip.track, clip.id) : nullptr;

      const float track_vol =
          (tp != nullptr) ? static_cast<float>(std::max(0.0, tp->volume.eval(t_ms_d))) : 1.0F;
      const float clip_vol =
          (cp != nullptr) ? static_cast<float>(std::max(0.0, cp->volume.eval(local_ms_d)))
                          : std::max(0.0F, clip.volume);
      const float fade_gain = compute_fade_gain(clip, params, eval_ts);
      const bool muted = (tp != nullptr && tp->mute) || (cp != nullptr && cp->mute) ||
                         (track_vol <= 0.0F) || (clip_vol <= 0.0F);
      const float eff_lin = muted ? 0.0F : (track_vol * clip_vol * fade_gain);

      DraftActiveAudioTrack item;
      if (const auto it = draft_data.track_names.find(clip.track);
          it != draft_data.track_names.end()) {
        item.track_id = it->second;
      } else {
        item.track_id = std::to_string(clip.track);
      }
      if (const auto it = draft_data.clip_names.find(clip.id); it != draft_data.clip_names.end()) {
        item.clip_id = it->second;
      } else {
        item.clip_id = std::to_string(clip.id);
      }
      if (const auto it = draft_data.asset_names.find(clip.asset_id);
          it != draft_data.asset_names.end()) {
        item.asset_id = it->second;
      } else {
        item.asset_id = std::to_string(clip.asset_id);
      }
      item.muted = muted;
      item.source_offset_ms = ns_to_ms(core::warp(clip, eval_ts));
      item.speed = clip.speed;
      item.reversed = clip.reversed;
      item.clip_volume = clip_vol;
      item.track_volume = track_vol;
      item.fade_gain = fade_gain;
      item.effective_gain_linear = eff_lin;
      item.effective_gain_db = linear_to_db(eff_lin);

      if (!muted) {
        has_audible_track = true;
        const auto match_it = std::find_if(
            full_req.clips.begin(), full_req.clips.end(),
            [&](const core::AudioClipRequest& c) noexcept {
              return c.track == clip.track && c.clip_id == clip.id;
            });
        if (match_it != full_req.clips.end()) {
          if (const Status pos = pipeline.position_sources(++epoch, start_ts); !pos.ok()) {
            return pos.error();
          }
          core::AudioRequest solo_req = full_req;
          solo_req.context.epoch = epoch;
          solo_req.active_tracks.assign(1U, clip.track);
          solo_req.clips.assign(1U, *match_it);
          committer.clear();
          const core::AudioResult solo_res = core::sync_wait(pipeline.execute(solo_req));
          if (!solo_res.ok()) {
            return ErrorCode::audio_failed;
          }
          const PcmLevelStats tr_levels = measure_pcm_levels(committer.pcm());
          item.track_rms_db = tr_levels.rms_db;
          item.track_peak_db = tr_levels.peak_db;
        }
      }

      snap.active_tracks.push_back(std::move(item));
    }

    snap.clipping_risk = (snap.mix_peak_db >= kClippingRiskDb);
    snap.silent_gap = (snap.mix_rms_db < kSilentGapDb) || !has_audible_track;
    snapshots.push_back(std::move(snap));
  }

  return snapshots;
}

Expected<DraftAudioAnalysisReport> analyze_draft_audio(std::string_view draft_path,
                                                       std::string_view resource_root,
                                                       const AudioAnalyzeOptions& options) {
  if (draft_path.empty() || options.peak_window_ms == 0U || options.min_silence_ms == 0U ||
      !std::isfinite(options.silence_threshold_db) || options.silence_threshold_db > 0.0F) {
    return ErrorCode::invalid_argument;
  }

  Expected<LoadedAudioDraft> loaded = load_draft_for_audio(draft_path, resource_root);
  if (!loaded) {
    return loaded.error();
  }
  const LoadedAudioDraft& draft_data = loaded.value();

  EditorRuntime runtime;
  runtime.params.publish(draft_data.effect_params);

  const core::AudioFormat afmt{48000U, 2U};
  detail::StreamingAudioAnalyzer analyzer(afmt.sample_rate, afmt.effective_layout(), options);
  StreamingAnalysisCommitter committer(analyzer);

  AudioPipelineConfig pipe_cfg;
  pipe_cfg.output_format = afmt;
  AudioPipeline pipeline(runtime, committer, pipe_cfg);
  const AudioCompileResult compiled = pipeline.compile(draft_data.content);
  if (!compiled.ok()) {
    return compiled.status.error();
  }

  constexpr std::uint64_t kEpoch = 1U;
  if (const Status pos = pipeline.position_sources(kEpoch, std::chrono::nanoseconds::zero());
      !pos.ok()) {
    return pos.error();
  }

  const std::int64_t total_samples =
      std::max<std::int64_t>(0, core::time_to_sample(draft_data.content.duration, afmt.sample_rate));
  const core::CancelView cancel{};
  std::int64_t cur_sample = 0;
  while (cur_sample < total_samples) {
    const std::int64_t chunk = std::min<std::int64_t>(kOfflineChunkFrames, total_samples - cur_sample);
    const core::AudioRequest req = pipeline.make_request(
        core::SampleRange{cur_sample, chunk}, kEpoch, cancel, 1.0, 1.0F, false);
    const core::AudioResult res = core::sync_wait(pipeline.execute(req));
    if (!res.ok()) {
      return ErrorCode::audio_failed;
    }
    cur_sample += chunk;
  }

  DraftAudioAnalysisReport report;
  report.audio = analyzer.finalize();
  if (report.audio.duration_ms == 0 && draft_data.content.duration.count() > 0) {
    report.audio.duration_ms = ns_to_ms(draft_data.content.duration);
  }
  const std::int64_t duration_ms = report.audio.duration_ms;
  report.video_cuts_ms = extract_video_cuts_ms(draft_data.content, duration_ms);
  report.unexpected_silent_ranges = extract_unexpected_silences(
      draft_data.content, draft_data.effect_params.get(), report.audio.silence_segments,
      duration_ms);
  return report;
}

}  // namespace yacut::editor
