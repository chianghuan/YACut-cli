// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_scene_analyze.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/editor/media_grabber.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

constexpr std::size_t kHistBins = 64U;
constexpr std::int64_t kMinSceneDurationMs = 500;
constexpr double kCombinedCutMadThreshold = 28.0;

struct SampledFrameMetrics {
  std::int64_t ts_ms = 0;
  bool valid = false;
  double mean_luma = 0.0;
  std::array<double, kHistBins> hist{};
  std::vector<std::uint8_t> luma_thumb;
};

std::int64_t ns_to_ms(std::chrono::nanoseconds ns) noexcept {
  return static_cast<std::int64_t>(std::llround(static_cast<double>(ns.count()) / 1'000'000.0));
}

SampledFrameMetrics extract_frame_metrics(const GrabbedFrame& frame, std::int64_t ts_ms) {
  SampledFrameMetrics out;
  out.ts_ms = ts_ms;
  if (frame.width == 0U || frame.height == 0U || frame.pixels.empty() ||
      frame.stride < frame.width * 4U) {
    return out;
  }

  std::array<std::uint64_t, kHistBins> counts{};
  std::uint64_t luma_sum = 0U;
  const std::uint32_t w = frame.width;
  const std::uint32_t h = frame.height;
  const std::uint32_t tw = (w + 1U) / 2U;
  const std::uint32_t th = (h + 1U) / 2U;
  out.luma_thumb.resize(static_cast<std::size_t>(tw) * th);

  for (std::uint32_t y = 0U; y < h; ++y) {
    const std::uint8_t* row = frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride;
    const bool sample_row = ((y & 1U) == 0U);
    const std::size_t thumb_row = static_cast<std::size_t>(y >> 1U) * tw;
    for (std::uint32_t x = 0U; x < w; ++x) {
      const std::uint8_t* px = row + static_cast<std::size_t>(x) * 4U;
      // BGRA8 -> BT.709 亮度近似 (54*R + 183*G + 19*B) >> 8
      const std::uint32_t luma =
          (19U * static_cast<std::uint32_t>(px[0]) + 183U * static_cast<std::uint32_t>(px[1]) +
           54U * static_cast<std::uint32_t>(px[2])) >>
          8U;
      const auto y8 = static_cast<std::uint8_t>(std::min<std::uint32_t>(luma, 255U));
      ++counts[static_cast<std::size_t>(y8 >> 2U)];
      luma_sum += y8;
      if (sample_row && ((x & 1U) == 0U)) {
        out.luma_thumb[thumb_row + static_cast<std::size_t>(x >> 1U)] = y8;
      }
    }
  }

  const double total_px = static_cast<double>(static_cast<std::uint64_t>(w) * h);
  if (total_px > 0.0) {
    out.mean_luma = static_cast<double>(luma_sum) / total_px;
    for (std::size_t b = 0U; b < kHistBins; ++b) {
      out.hist[b] = static_cast<double>(counts[b]) / total_px;
    }
  }
  out.valid = true;
  return out;
}

double hist_chi_square(const std::array<double, kHistBins>& a,
                       const std::array<double, kHistBins>& b) noexcept {
  double sum = 0.0;
  for (std::size_t i = 0U; i < kHistBins; ++i) {
    const double d = a[i] - b[i];
    const double denom = a[i] + b[i];
    if (denom > 1e-9) {
      sum += (d * d) / denom;
    }
  }
  return 0.5 * sum;
}

double compute_luma_mad(const std::vector<std::uint8_t>& a,
                        const std::vector<std::uint8_t>& b) noexcept {
  const std::size_t n = std::min(a.size(), b.size());
  if (n == 0U) {
    return 0.0;
  }
  std::uint64_t sum = 0U;
  for (std::size_t i = 0U; i < n; ++i) {
    const int diff = static_cast<int>(a[i]) - static_cast<int>(b[i]);
    sum += static_cast<std::uint64_t>(diff >= 0 ? diff : -diff);
  }
  return static_cast<double>(sum) / static_cast<double>(n);
}

std::string format_scene_label(std::uint32_t scene_id, std::int64_t ts_ms,
                               std::int64_t dur_ms) {
  const std::int64_t clamped_ts = std::max<std::int64_t>(0, ts_ms);
  const std::int64_t total_tenths = (clamped_ts + 50) / 100;
  const std::int64_t tenths = total_tenths % 10;
  const std::int64_t total_sec = total_tenths / 10;
  const std::int64_t mins = total_sec / 60;
  const std::int64_t secs = total_sec % 60;
  const double dur_sec = static_cast<double>(std::max<std::int64_t>(0, dur_ms)) / 1000.0;

  char buf[64];
  std::snprintf(buf, sizeof(buf), "S%02u %02lld:%02lld.%lld (%.1fs)",
                static_cast<unsigned>(scene_id), static_cast<long long>(mins),
                static_cast<long long>(secs), static_cast<long long>(tenths), dur_sec);
  return std::string(buf);
}

std::pair<std::uint32_t, std::uint32_t> compute_analysis_dimensions(std::uint32_t src_w,
                                                                    std::uint32_t src_h) noexcept {
  const std::uint32_t w = std::max<std::uint32_t>(src_w, 1U);
  const std::uint32_t h = std::max<std::uint32_t>(src_h, 1U);
  if (w >= h) {
    const std::uint32_t out_w = 160U;
    const std::uint32_t out_h = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(
            std::llround(160.0 * static_cast<double>(h) / static_cast<double>(w))),
        16U, 160U);
    return {out_w, out_h};
  }
  const std::uint32_t out_h = 160U;
  const std::uint32_t out_w = std::clamp<std::uint32_t>(
      static_cast<std::uint32_t>(
          std::llround(160.0 * static_cast<double>(w) / static_cast<double>(h))),
      16U, 160U);
  return {out_w, out_h};
}

}  // namespace

Expected<SceneAnalysisReport> analyze_media_scenes(std::string_view media_path,
                                                   const SceneAnalyzeOptions& options) {
  if (media_path.empty() || options.sample_step_ms == 0U ||
      !std::isfinite(options.scene_threshold) || options.scene_threshold <= 0.0 ||
      !std::isfinite(options.static_mad_threshold) || options.static_mad_threshold < 0.0 ||
      !std::isfinite(options.black_luma_threshold) || options.black_luma_threshold < 0.0) {
    return ErrorCode::invalid_argument;
  }

  MediaGrabberConfig cfg;
  cfg.prefer_gpu = false;
  cfg.worker_threads = 2U;
  Expected<std::unique_ptr<MediaGrabber>> opened = MediaGrabber::open(media_path, cfg);
  if (!opened) {
    return opened.error();
  }
  MediaGrabber& grabber = *opened.value();

  const std::int64_t duration_ms = std::max<std::int64_t>(0, ns_to_ms(grabber.duration()));
  SceneAnalysisReport report;
  report.duration_ms = duration_ms;
  if (duration_ms <= 0) {
    return report;
  }

  const auto step_ms = static_cast<std::int64_t>(options.sample_step_ms);
  std::vector<std::chrono::nanoseconds> timestamps;
  for (std::int64_t t = 0; t < duration_ms; t += step_ms) {
    timestamps.push_back(std::chrono::milliseconds(t));
  }
  if (timestamps.empty()) {
    timestamps.push_back(std::chrono::nanoseconds::zero());
  }

  const auto [grab_w, grab_h] = compute_analysis_dimensions(grabber.width(), grabber.height());
  MediaGrabOptions grab_opts;
  grab_opts.width = grab_w;
  grab_opts.height = grab_h;
  grab_opts.fill_mode = core::FillMode::aspect_fit;
  grab_opts.tolerance =
      GrabTolerance::within(std::chrono::milliseconds(std::max<std::int64_t>(1, step_ms / 2)));

  std::vector<SampledFrameMetrics> samples(timestamps.size());
  std::mutex samples_mutex;
  Status batch_status{};

  const Status started = grabber.grab_batch_async(
      timestamps,
      [&](GrabBatchItem item) {
        if (item.request_index >= samples.size() || !item.frame) {
          return;
        }
        const std::int64_t req_ms = ns_to_ms(item.requested_pts);
        SampledFrameMetrics metrics = extract_frame_metrics(item.frame.value(), req_ms);
        std::lock_guard<std::mutex> lock(samples_mutex);
        samples[item.request_index] = std::move(metrics);
      },
      [&](const GrabBatchSummary& summary) {
        std::lock_guard<std::mutex> lock(samples_mutex);
        batch_status = summary.status;
      },
      grab_opts);
  if (!started.ok()) {
    return started.error();
  }
  if (const Status waited = grabber.wait_batch(); !waited.ok()) {
    return waited.error();
  }
  if (!batch_status.ok()) {
    return batch_status.error();
  }

  // 过滤出有效样本（保持时间升序）。
  std::vector<SampledFrameMetrics> valid_samples;
  valid_samples.reserve(samples.size());
  for (SampledFrameMetrics& s : samples) {
    if (s.valid) {
      valid_samples.push_back(std::move(s));
    }
  }
  if (valid_samples.empty()) {
    DetectedScene single;
    single.id = 1U;
    single.start_ms = 0;
    single.end_ms = duration_ms;
    single.duration_ms = duration_ms;
    single.representative_ms = (duration_ms * 45) / 100;
    report.scenes.push_back(single);
    return report;
  }

  const std::size_t n = valid_samples.size();
  std::vector<double> chi2_diff(n, 0.0);
  std::vector<double> mad_diff(n, 0.0);
  for (std::size_t i = 1U; i < n; ++i) {
    chi2_diff[i] = hist_chi_square(valid_samples[i - 1U].hist, valid_samples[i].hist);
    mad_diff[i] = compute_luma_mad(valid_samples[i - 1U].luma_thumb, valid_samples[i].luma_thumb);
  }

  // 1. 场景切点识别（直方图卡方距离尖峰，最短场景 ~500 ms）。
  std::vector<std::size_t> cut_indices;
  cut_indices.push_back(0U);
  for (std::size_t i = 1U; i < n; ++i) {
    const bool strong_cut =
        (chi2_diff[i] >= options.scene_threshold) ||
        (chi2_diff[i] >= options.scene_threshold * 0.75 && mad_diff[i] >= kCombinedCutMadThreshold);
    if (strong_cut &&
        (valid_samples[i].ts_ms - valid_samples[cut_indices.back()].ts_ms) >= kMinSceneDurationMs) {
      cut_indices.push_back(i);
    }
  }

  report.scenes.reserve(cut_indices.size());
  for (std::size_t sc = 0U; sc < cut_indices.size(); ++sc) {
    const std::size_t idx_lo = cut_indices[sc];
    const std::size_t idx_hi = (sc + 1U < cut_indices.size()) ? cut_indices[sc + 1U] : n;
    const std::int64_t start_ms = (sc == 0U) ? 0 : valid_samples[idx_lo].ts_ms;
    const std::int64_t end_ms =
        (sc + 1U < cut_indices.size()) ? valid_samples[idx_hi].ts_ms : duration_ms;
    const std::int64_t dur_ms = std::max<std::int64_t>(0, end_ms - start_ms);

    double luma_sum = 0.0;
    double mad_sum = 0.0;
    std::size_t mad_count = 0U;
    for (std::size_t k = idx_lo; k < idx_hi; ++k) {
      luma_sum += valid_samples[k].mean_luma;
      if (k > idx_lo) {
        mad_sum += mad_diff[k];
        ++mad_count;
      }
    }
    const double avg_luma = luma_sum / static_cast<double>(std::max<std::size_t>(1U, idx_hi - idx_lo));
    const double motion = (mad_count > 0U) ? (mad_sum / static_cast<double>(mad_count)) : 0.0;

    // 代表帧优先取场景 45% 位置附近首个非黑帧。
    const std::int64_t target_rep_ms = start_ms + (dur_ms * 45) / 100;
    std::int64_t rep_ms = target_rep_ms;
    std::int64_t best_dist = std::numeric_limits<std::int64_t>::max();
    for (std::size_t k = idx_lo; k < idx_hi; ++k) {
      if (valid_samples[k].mean_luma <= options.black_luma_threshold) {
        continue;
      }
      const std::int64_t dist = std::llabs(valid_samples[k].ts_ms - target_rep_ms);
      if (dist < best_dist) {
        best_dist = dist;
        rep_ms = valid_samples[k].ts_ms;
      }
    }

    DetectedScene scene;
    scene.id = static_cast<std::uint32_t>(sc + 1U);
    scene.start_ms = start_ms;
    scene.end_ms = end_ms;
    scene.duration_ms = dur_ms;
    scene.representative_ms = std::clamp<std::int64_t>(rep_ms, start_ms, std::max(start_ms, end_ms - 1));
    scene.motion_score = motion;
    scene.is_static = (motion <= options.static_mad_threshold);
    scene.is_black = (avg_luma <= options.black_luma_threshold);
    report.scenes.push_back(scene);
  }

  // 2. 连续静止区间检测（低 MAD 持续 >= min_static_ms）。
  bool in_static = false;
  std::int64_t static_start = 0;
  std::int64_t static_end = 0;
  auto flush_static = [&]() {
    if (!in_static) {
      return;
    }
    const std::int64_t dur = static_end - static_start;
    if (dur >= static_cast<std::int64_t>(options.min_static_ms)) {
      report.static_ranges.push_back(TimeRangeSegment{static_start, static_end, dur});
    }
    in_static = false;
  };
  for (std::size_t i = 1U; i < n; ++i) {
    if (mad_diff[i] <= options.static_mad_threshold) {
      if (!in_static) {
        in_static = true;
        static_start = valid_samples[i - 1U].ts_ms;
      }
      static_end = (i + 1U < n) ? valid_samples[i + 1U].ts_ms : duration_ms;
    } else {
      flush_static();
    }
  }
  flush_static();

  // 3. 连续黑帧区间检测（平均亮度 <= black_luma_threshold）。
  bool in_black = false;
  std::int64_t black_start = 0;
  std::int64_t black_end = 0;
  auto flush_black = [&]() {
    if (!in_black) {
      return;
    }
    const std::int64_t dur = std::max<std::int64_t>(0, black_end - black_start);
    if (dur > 0) {
      report.black_frames.push_back(TimeRangeSegment{black_start, black_end, dur});
    }
    in_black = false;
  };
  for (std::size_t i = 0U; i < n; ++i) {
    const std::int64_t seg_end = (i + 1U < n) ? valid_samples[i + 1U].ts_ms : duration_ms;
    if (valid_samples[i].mean_luma <= options.black_luma_threshold) {
      if (!in_black) {
        in_black = true;
        black_start = valid_samples[i].ts_ms;
      }
      black_end = seg_end;
    } else {
      flush_black();
    }
  }
  flush_black();

  return report;
}

Expected<SceneAnalysisReport> analyze_draft_scenes(std::string_view draft_path,
                                                   std::string_view resource_root) {
  (void)resource_root;
  if (draft_path.empty()) {
    return ErrorCode::invalid_argument;
  }

  std::ifstream in(core::utf8_to_path(draft_path), std::ios::binary);
  if (!in.is_open()) {
    return ErrorCode::container_open_failed;
  }
  std::string json_text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (json_text.empty()) {
    return ErrorCode::invalid_argument;
  }

  Expected<draft::ParseResult> parsed = draft::parse_draft(json_text);
  if (!parsed) {
    return parsed.error();
  }

  SceneAnalysisReport report;
  const draft::DraftDocument& doc = parsed.value().document;
  if (!doc.topology) {
    return report;
  }

  const std::int64_t auto_end_ms = draft::resolve_auto_end_ms(*doc.topology);
  std::int64_t duration_ms = 0;
  std::vector<std::int64_t> boundaries;
  for (const draft::DraftTrack& track : doc.topology->tracks) {
    for (const draft::DraftClip& clip : track.clips) {
      const std::int64_t end_ms = draft::resolve_clip_end_ms(clip, auto_end_ms);
      if (end_ms > duration_ms) {
        duration_ms = end_ms;
      }
      if (track.kind == draft::TrackKind::video && !track.is_adjustment &&
          end_ms > clip.timeline_start_ms) {
        boundaries.push_back(std::max<std::int64_t>(0, clip.timeline_start_ms));
        boundaries.push_back(end_ms);
      }
    }
  }

  report.duration_ms = duration_ms;
  if (duration_ms <= 0) {
    return report;
  }

  boundaries.push_back(0);
  boundaries.push_back(duration_ms);
  std::sort(boundaries.begin(), boundaries.end());
  boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());

  std::uint32_t next_id = 1U;
  for (std::size_t i = 0U; i + 1U < boundaries.size(); ++i) {
    const std::int64_t start_ms = boundaries[i];
    const std::int64_t end_ms = boundaries[i + 1U];
    if (end_ms <= start_ms) {
      continue;
    }
    const std::int64_t dur_ms = end_ms - start_ms;
    DetectedScene scene;
    scene.id = next_id++;
    scene.start_ms = start_ms;
    scene.end_ms = end_ms;
    scene.duration_ms = dur_ms;
    scene.representative_ms = start_ms + (dur_ms * 45) / 100;
    report.scenes.push_back(scene);
  }
  return report;
}

std::vector<std::uint32_t> select_scene_indices_for_sheet(
    const SceneAnalysisReport& report, std::uint32_t max_cells,
    std::vector<std::int64_t>& out_timestamps, std::vector<std::string>& out_labels) {
  out_timestamps.clear();
  out_labels.clear();
  std::vector<std::uint32_t> selected_ids;
  if (report.scenes.empty() || max_cells == 0U) {
    return selected_ids;
  }

  const std::size_t n = report.scenes.size();
  if (n == 1U) {
    const DetectedScene& s = report.scenes.front();
    const std::int64_t dur = std::max<std::int64_t>(0, s.duration_ms);
    const std::uint32_t desired =
        std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::max<std::int64_t>(4, dur / 2000)),
                                  4U, 9U);
    const std::uint32_t count = std::max<std::uint32_t>(1U, std::min(max_cells, desired));
    out_timestamps.reserve(count);
    out_labels.reserve(count);
    for (std::uint32_t i = 0U; i < count; ++i) {
      const std::int64_t ts =
          s.start_ms + (dur * static_cast<std::int64_t>(2U * i + 1U)) /
                           static_cast<std::int64_t>(2U * count);
      out_timestamps.push_back(ts);
      out_labels.push_back(format_scene_label(s.id, ts, dur));
    }
    selected_ids.push_back(s.id);
    return selected_ids;
  }

  if (n <= static_cast<std::size_t>(max_cells)) {
    selected_ids.reserve(n);
    out_timestamps.reserve(n);
    out_labels.reserve(n);
    for (const DetectedScene& s : report.scenes) {
      selected_ids.push_back(s.id);
      out_timestamps.push_back(s.representative_ms);
      out_labels.push_back(format_scene_label(s.id, s.representative_ms, s.duration_ms));
    }
    return selected_ids;
  }

  // 场景数超过 max_cells：必留首尾场景，中间按时长与运动显著度加权择优（过滤 <500ms 闪切）。
  std::vector<std::size_t> chosen;
  chosen.reserve(max_cells);
  chosen.push_back(0U);
  if (max_cells >= 2U) {
    chosen.push_back(n - 1U);
  }

  if (max_cells > 2U) {
    double max_dur = 1.0;
    double max_mot = 0.0;
    for (std::size_t i = 1U; i + 1U < n; ++i) {
      max_dur = std::max(max_dur, static_cast<double>(report.scenes[i].duration_ms));
      max_mot = std::max(max_mot, report.scenes[i].motion_score);
    }

    struct ScoredIndex {
      std::size_t index = 0U;
      double score = 0.0;
    };
    std::vector<ScoredIndex> candidates;
    candidates.reserve(n - 2U);
    for (std::size_t i = 1U; i + 1U < n; ++i) {
      const DetectedScene& s = report.scenes[i];
      const double dur_norm = static_cast<double>(s.duration_ms) / max_dur;
      const double mot_norm = (max_mot > 1e-6) ? (s.motion_score / max_mot) : 0.0;
      double score = 0.6 * dur_norm + 0.4 * mot_norm;
      if (s.duration_ms < kMinSceneDurationMs) {
        score *= 0.1;
      }
      if (s.is_black) {
        score *= 0.2;
      }
      candidates.push_back(ScoredIndex{i, score});
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const ScoredIndex& a, const ScoredIndex& b) noexcept {
                       return a.score > b.score;
                     });
    const std::size_t need = static_cast<std::size_t>(max_cells) - 2U;
    for (std::size_t k = 0U; k < need && k < candidates.size(); ++k) {
      chosen.push_back(candidates[k].index);
    }
  }

  std::sort(chosen.begin(), chosen.end());
  selected_ids.reserve(chosen.size());
  out_timestamps.reserve(chosen.size());
  out_labels.reserve(chosen.size());
  for (std::size_t idx : chosen) {
    const DetectedScene& s = report.scenes[idx];
    selected_ids.push_back(s.id);
    out_timestamps.push_back(s.representative_ms);
    out_labels.push_back(format_scene_label(s.id, s.representative_ms, s.duration_ms));
  }
  return selected_ids;
}

}  // namespace yacut::editor
