// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_grabber.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/run_on.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/clip_decode_session.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;
using detail::GrabRequestSlot;

constexpr std::size_t kMediaGrabBatchAdmissionCapacity = 4;
constexpr core::TrackId kSingleTrackId = 1;
constexpr core::ClipId kSingleClipId = 1;
constexpr core::SourceId kSingleSourceId = 1;

struct MediaGrabBatchSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  bool cancel_requested = false;
  Status failure_status{};
};

std::chrono::nanoseconds sat_sub_ns(std::chrono::nanoseconds a,
                                    std::chrono::nanoseconds b) noexcept {
  if (b <= std::chrono::nanoseconds::zero()) {
    return a;
  }
  const std::int64_t min_v = std::chrono::nanoseconds::min().count();
  if (a.count() <= min_v + b.count()) {
    return std::chrono::nanoseconds::min();
  }
  return a - b;
}

std::chrono::nanoseconds sat_add_ns(std::chrono::nanoseconds a,
                                    std::chrono::nanoseconds b) noexcept {
  if (b <= std::chrono::nanoseconds::zero()) {
    return a;
  }
  const std::int64_t max_v = std::chrono::nanoseconds::max().count();
  if (a.count() >= max_v - b.count()) {
    return std::chrono::nanoseconds::max();
  }
  return a + b;
}

std::uint64_t abs_dist_ns(std::chrono::nanoseconds a, std::chrono::nanoseconds b) noexcept {
  const std::int64_t diff = a.count() - b.count();
  return static_cast<std::uint64_t>(diff < 0 ? -(diff + 1) + 1ULL : diff);
}

GrabTolerance sanitize_tolerance(GrabTolerance tol) noexcept {
  if (tol.before < std::chrono::nanoseconds::zero()) {
    tol.before = std::chrono::nanoseconds::zero();
  }
  if (tol.after < std::chrono::nanoseconds::zero()) {
    tol.after = std::chrono::nanoseconds::zero();
  }
  return tol;
}

// 计算 MP4/MOV 等 B 帧容器索引 DTS→PTS 的近似平移量：
// FFmpeg mov 的 AVIndexEntry::timestamp 存的是 DTS（首关键帧常为负 priming 偏移，如 -33.3ms，对应 PTS=0），
// 而 av_seek_frame(..., AVSEEK_FLAG_BACKWARD) 按呈现时间比较，直接拿原始 DTS 定位会错退回上一 GOP。
std::chrono::nanoseconds estimate_keyframe_dts_to_pts_shift(
    const core::KeyframeIndex* keyframes) noexcept {
  if (keyframes == nullptr || keyframes->empty()) {
    return std::chrono::nanoseconds::zero();
  }
  const std::chrono::nanoseconds first = keyframes->entries().front().pts;
  return first < std::chrono::nanoseconds::zero() ? -first : std::chrono::nanoseconds::zero();
}

// 计算单关键帧 BACKWARD seek 的安全落点：在估计的关键帧 PTS 上叠加有界缓冲（上限 200ms 且不超过到
// 下一关键帧半距），吸收无 priming 偏移流中多帧 B 帧 ctts 与微秒舍入误差，防止退回上一 GOP，
// 同时绝不越过下一关键帧或素材时长。
std::chrono::nanoseconds safe_keyframe_seek_pts(const std::vector<core::Keyframe>& entries,
                                                std::size_t idx, std::chrono::nanoseconds shift,
                                                std::chrono::nanoseconds duration) noexcept {
  const std::chrono::nanoseconds est_pts =
      std::max(std::chrono::nanoseconds::zero(), entries[idx].pts + shift);
  std::chrono::nanoseconds cushion = std::chrono::milliseconds(200);
  if (idx + 1U < entries.size()) {
    const std::chrono::nanoseconds next_est =
        std::max(est_pts, entries[idx + 1U].pts + shift);
    const std::chrono::nanoseconds half_gap = (next_est - est_pts) / 2;
    cushion = std::min(cushion, half_gap);
  }
  std::chrono::nanoseconds seek_pts = sat_add_ns(est_pts, cushion);
  if (duration > std::chrono::nanoseconds::zero() && seek_pts >= duration) {
    seek_pts = duration - std::chrono::nanoseconds{1};
  }
  return std::max(std::chrono::nanoseconds::zero(), seek_pts);
}

struct ResolvedGrabTarget {
  std::chrono::nanoseconds decode_pts{0};
  bool keyframe_only = false;
  std::chrono::nanoseconds tolerance_before{0};
  std::chrono::nanoseconds tolerance_after{0};
};

// 第 1 层（关键帧索引前后短路）与第 2 层（容差提前停解）的目标解析：
// - 精确模式：按 effective_pts 常规解码；
// - 有容差且索引内存在关键帧落入 [effective_pts - before, effective_pts + after] 闭区间：
//   吸附到距 effective_pts 最近的关键帧（等距取前），以单帧 keyframe_only 解码；
// - 若明确要求 keyframe_before / nearest_keyframe（before == max）但索引为空或窗口内无匹配项
//   （如容器首关键帧晚于 target）：统一走 ClipDecoder::keyframe_mode（不退化为全段解码）；
// - 有限容差窗口内无关键帧：保留 tolerance_before / tolerance_after，交由 ClipDecoder 做
//   第 0 层缓存命中与第 2 层首达早停。
ResolvedGrabTarget resolve_grab_target(std::chrono::nanoseconds effective_pts, GrabTolerance tol,
                                       const core::KeyframeIndex* keyframes,
                                       std::chrono::nanoseconds duration) noexcept {
  ResolvedGrabTarget out;
  out.decode_pts = effective_pts;
  if (tol.is_exact()) {
    return out;
  }

  std::chrono::nanoseconds lo = sat_sub_ns(effective_pts, tol.before);
  std::chrono::nanoseconds hi = sat_add_ns(effective_pts, tol.after);
  if (lo < std::chrono::nanoseconds::zero()) {
    lo = std::chrono::nanoseconds::zero();
  }
  if (duration > std::chrono::nanoseconds::zero() && hi >= duration) {
    hi = duration - std::chrono::nanoseconds{1};
  }

  if (keyframes != nullptr && !keyframes->empty()) {
    const auto& entries = keyframes->entries();
    const std::chrono::nanoseconds shift = estimate_keyframe_dts_to_pts_shift(keyframes);
    const std::chrono::nanoseconds query_raw = effective_pts - shift;

    const auto it = std::upper_bound(
        entries.begin(), entries.end(), query_raw,
        [](std::chrono::nanoseconds q, const core::Keyframe& kf) noexcept { return q < kf.pts; });

    std::optional<std::size_t> before_idx;
    if (it != entries.begin()) {
      const std::size_t idx = static_cast<std::size_t>(std::distance(entries.begin(), it) - 1);
      const std::chrono::nanoseconds est =
          std::max(std::chrono::nanoseconds::zero(), entries[idx].pts + shift);
      if (est >= lo && est <= hi) {
        before_idx = idx;
      }
    }
    std::optional<std::size_t> after_idx;
    if (it != entries.end()) {
      const std::size_t idx = static_cast<std::size_t>(std::distance(entries.begin(), it));
      const std::chrono::nanoseconds est =
          std::max(std::chrono::nanoseconds::zero(), entries[idx].pts + shift);
      if (est >= lo && est <= hi) {
        after_idx = idx;
      }
    }

    std::optional<std::size_t> chosen_idx;
    if (before_idx.has_value() && after_idx.has_value()) {
      const std::chrono::nanoseconds est_b =
          std::max(std::chrono::nanoseconds::zero(), entries[*before_idx].pts + shift);
      const std::chrono::nanoseconds est_a =
          std::max(std::chrono::nanoseconds::zero(), entries[*after_idx].pts + shift);
      const std::uint64_t d_before = abs_dist_ns(effective_pts, est_b);
      const std::uint64_t d_after = abs_dist_ns(est_a, effective_pts);
      chosen_idx = (d_after < d_before) ? after_idx : before_idx;
    } else if (before_idx.has_value()) {
      chosen_idx = before_idx;
    } else if (after_idx.has_value()) {
      chosen_idx = after_idx;
    }

    if (chosen_idx.has_value()) {
      out.decode_pts = safe_keyframe_seek_pts(entries, *chosen_idx, shift, duration);
      out.keyframe_only = true;
      return out;
    }
  }

  if (tol.before == std::chrono::nanoseconds::max()) {
    out.keyframe_only = true;
    return out;
  }

  out.tolerance_before = tol.before;
  out.tolerance_after = tol.after;
  return out;
}

struct MediaBatchGroup {
  std::chrono::nanoseconds effective_pts{0};
  ResolvedGrabTarget target{};
  std::vector<GrabRequestSlot> requests;
};

// 第 3 层（批量容差归并去重）：
// - 先做越界容错钳位 [0, duration - 1ns]；
// - 再做关键帧索引吸附；吸附到同一关键帧或钳位到同一时刻的请求归并为 1 次解码、多份分发；
// - 最终按 decode_pts 升序排列，最大化顺序解码与同 GOP 缓存命中。
std::vector<MediaBatchGroup> build_media_batch_groups(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::chrono::nanoseconds duration,
    GrabTolerance tol, const core::KeyframeIndex* keyframes) {
  struct Entry {
    std::chrono::nanoseconds clamped{0};
    ResolvedGrabTarget resolved{};
    std::size_t index = 0;
  };
  std::vector<Entry> entries;
  entries.reserve(timestamps.size());

  const bool has_duration = duration > std::chrono::nanoseconds::zero();
  const std::chrono::nanoseconds max_valid =
      has_duration ? (duration - std::chrono::nanoseconds{1}) : std::chrono::nanoseconds::zero();

  for (std::size_t i = 0; i < timestamps.size(); ++i) {
    std::chrono::nanoseconds clamped =
        timestamps[i] < std::chrono::nanoseconds::zero() ? std::chrono::nanoseconds::zero()
                                                         : timestamps[i];
    if (has_duration && clamped >= duration) {
      clamped = max_valid;
    }
    entries.push_back(Entry{clamped, resolve_grab_target(clamped, tol, keyframes, duration), i});
  }

  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    if (a.resolved.decode_pts != b.resolved.decode_pts) {
      return a.resolved.decode_pts < b.resolved.decode_pts;
    }
    if (a.resolved.keyframe_only != b.resolved.keyframe_only) {
      return a.resolved.keyframe_only && !b.resolved.keyframe_only;
    }
    if (a.clamped != b.clamped) {
      return a.clamped < b.clamped;
    }
    return a.index < b.index;
  });

  std::vector<MediaBatchGroup> groups;
  groups.reserve(entries.size());
  for (const Entry& e : entries) {
    const bool can_merge =
        !groups.empty() &&
        ((e.resolved.keyframe_only && groups.back().target.keyframe_only &&
          e.resolved.decode_pts == groups.back().target.decode_pts) ||
         (!e.resolved.keyframe_only && !groups.back().target.keyframe_only &&
          e.clamped == groups.back().effective_pts));
    if (can_merge) {
      groups.back().requests.push_back(GrabRequestSlot{e.index, timestamps[e.index]});
    } else {
      MediaBatchGroup g;
      g.effective_pts = e.clamped;
      g.target = e.resolved;
      g.requests.push_back(GrabRequestSlot{e.index, timestamps[e.index]});
      groups.push_back(std::move(g));
    }
  }
  return groups;
}

std::shared_ptr<hal::IRenderer> try_create_gpu_color_renderer(
    const core::BackendRegistry& backends, const MediaGrabberConfig& config) {
  if (!config.prefer_gpu && config.preferred_renderer.empty()) {
    return nullptr;
  }
  auto try_one = [&](std::string_view name) -> std::shared_ptr<hal::IRenderer> {
    if (name.empty()) {
      return nullptr;
    }
    Expected<std::unique_ptr<core::Backend>> created =
        backends.create(core::BackendKind::renderer, name);
    if (!created || !created.value()) {
      return nullptr;
    }
    auto* backend = dynamic_cast<hal::RendererBackend*>(created.value().get());
    if (backend == nullptr) {
      return nullptr;
    }
    std::shared_ptr<hal::IRenderer> r = backend->take_renderer();
    if (!r || r->color_convert_renderer() == nullptr) {
      return nullptr;
    }
    return r;
  };

  if (!config.preferred_renderer.empty()) {
    if (auto r = try_one(config.preferred_renderer)) {
      return r;
    }
  }
  if (config.prefer_gpu) {
    for (const core::BackendInfo& info : backends.available(core::BackendKind::renderer)) {
      if (!config.preferred_renderer.empty() && info.name == config.preferred_renderer) {
        continue;
      }
      if (auto r = try_one(info.name)) {
        return r;
      }
    }
  }
  return nullptr;
}

core::ClipRequest make_clip_request(std::chrono::nanoseconds source_ts,
                                    std::chrono::nanoseconds duration) noexcept {
  core::ClipRequest req;
  req.track = kSingleTrackId;
  req.clip_id = kSingleClipId;
  req.source = kSingleSourceId;
  req.layer = 0;
  req.source_ts = source_ts;
  req.source_in = std::chrono::nanoseconds::zero();
  req.source_out = duration > std::chrono::nanoseconds::zero() ? duration
                                                               : std::chrono::nanoseconds::max();
  req.speed = 1.0;
  req.reversed = false;
  return req;
}

core::ClipDecodeOp make_decode_op(std::chrono::nanoseconds source_ts,
                                  std::chrono::nanoseconds duration) noexcept {
  core::ClipDecodeOp op;
  op.track_id = kSingleTrackId;
  op.clip_id = kSingleClipId;
  op.source_id = kSingleSourceId;
  op.layer = 0;
  op.source_ts = source_ts;
  op.source_in = std::chrono::nanoseconds::zero();
  op.source_out = duration > std::chrono::nanoseconds::zero() ? duration
                                                              : std::chrono::nanoseconds::max();
  op.speed = 1.0;
  op.reversed = false;
  return op;
}

}  // namespace

class MediaGrabber::Impl {
 public:
  Impl(std::string_view media_path, MediaGrabberConfig config) {
    open_status_ = open_internal(media_path, std::move(config));
    if (!open_status_.ok()) {
      teardown_resources();
    }
  }

  ~Impl() { close(); }

  bool valid() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return !closed_ && open_status_.ok() && session_ != nullptr;
  }

  Status status() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
      return ErrorCode::not_ready;
    }
    return open_status_;
  }

  bool using_gpu_renderer() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return !closed_ && gpu_renderer_ != nullptr;
  }

  bool batch_running() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return batch_running_;
  }

  std::uint32_t width() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (!closed_ && open_status_.ok()) ? display_width_ : 0U;
  }

  std::uint32_t height() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (!closed_ && open_status_.ok()) ? display_height_ : 0U;
  }

  std::chrono::nanoseconds duration() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (!closed_ && open_status_.ok()) ? duration_ : std::chrono::nanoseconds::zero();
  }

  std::vector<std::chrono::nanoseconds> keyframe_timestamps(
      const KeyframeFilterOptions& filter) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return collect_keyframe_timestamps_locked(filter);
  }

  Status cancel_batch() noexcept {
    std::shared_ptr<MediaGrabBatchSignal> sig;
    std::shared_ptr<RealClipDecodeSession> session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sig = active_batch_signal_;
      session = session_;
    }
    if (!sig) {
      return {};
    }
    {
      std::lock_guard<std::mutex> lock(sig->mutex);
      sig->cancel_requested = true;
    }
    sig->cv.notify_all();
    epochs_.advance();
    if (session) {
      session->abort_in_flight(/*permanent=*/false);
    }
    return {};
  }

  Status wait_batch() {
    std::thread to_join;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (batch_thread_.joinable()) {
        to_join = std::move(batch_thread_);
      }
    }
    if (to_join.joinable()) {
      to_join.join();
    }
    return {};
  }

  void close() noexcept {
    static_cast<void>(cancel_batch());
    static_cast<void>(wait_batch());
    std::shared_ptr<RealClipDecodeSession> session;
    std::shared_ptr<hal::IRenderer> gpu_renderer;
    std::vector<std::unique_ptr<hal::IImageEncoder>> encoders;
    std::unique_ptr<core::SerialExecutor> sink_exec;
    std::unique_ptr<core::SerialExecutor> decode_exec;
    std::unique_ptr<core::SerialExecutor> io_exec;
    std::unique_ptr<core::ThreadPoolExecutor> pool;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) {
        return;
      }
      closed_ = true;
      active_batch_signal_.reset();
      batch_running_ = false;
      has_grabbed_ = false;
      session = std::move(session_);
      gpu_renderer = std::move(gpu_renderer_);
      encoders = std::move(encoders_);
      sink_exec = std::move(sink_exec_);
      decode_exec = std::move(decode_exec_);
      io_exec = std::move(io_exec_);
      pool = std::move(pool_);
    }
    // 严格按依赖逆序释放：先关闭解码会话（需借助 io_exec_ 排空），再销毁渲染器与执行器。
    if (session) {
      session->close();
      session.reset();
    }
    if (gpu_renderer) {
      gpu_renderer->reset_pools();
      gpu_renderer.reset();
    }
    encoders.clear();
    sink_exec.reset();
    decode_exec.reset();
    io_exec.reset();
    pool.reset();
  }

  Expected<GrabbedFrame> grab(std::chrono::nanoseconds pts, const MediaGrabOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    return grab_locked(pts, options);
  }

  Status save(std::chrono::nanoseconds pts, std::string_view output_path,
              const MediaGrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !open_status_.ok() || !session_ || encoders_.empty()) {
      return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
    }
    if (batch_running_ || output_path.empty()) {
      return ErrorCode::invalid_argument;
    }
    MediaGrabOptions grab_opts = options.grab;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }
    Expected<GrabbedFrame> frame = grab_locked(pts, grab_opts);
    if (!frame) {
      return frame.error();
    }
    hal::ImageInput input;
    input.data = frame.value().pixels.data();
    input.width = frame.value().width;
    input.height = frame.value().height;
    input.stride = frame.value().stride;
    input.format = frame.value().format;

    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.webp_quality = options.webp_quality;
    enc_opts.webp_lossless = options.webp_lossless;
    enc_opts.color = options.color;
    return detail::encode_image_to_file(encoders_, input, output_path, enc_opts);
  }

  Expected<std::vector<std::string>> save_batch(
      const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
      std::string_view prefix, const MediaGrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !open_status_.ok() || !session_ || encoders_.empty()) {
      return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
    }
    if (batch_running_ || output_dir.empty() || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    MediaGrabOptions grab_opts = options.grab;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }
    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.webp_quality = options.webp_quality;
    enc_opts.webp_lossless = options.webp_lossless;
    enc_opts.color = options.color;

    const std::string ext = detail::image_format_extension(options.format);
    std::vector<std::string> paths(timestamps.size());

    const Status batch_st = run_batch_pipeline_locked(
        timestamps, grab_opts,
        [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
          hal::ImageInput input;
          input.data = frame.pixels.data();
          input.width = frame.width;
          input.height = frame.height;
          input.stride = frame.stride;
          input.format = frame.format;

          for (const GrabRequestSlot& slot : group.requests) {
            char num_buf[32];
            std::snprintf(num_buf, sizeof(num_buf), "%04zu", slot.request_index);
            std::string file_path(output_dir);
            if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
              file_path.push_back('/');
            }
            file_path += prefix;
            file_path += num_buf;
            file_path += ext;

            if (const Status st =
                    detail::encode_image_to_file(encoders_, input, file_path, enc_opts);
                !st.ok()) {
              return st;
            }
            paths[slot.request_index] = std::move(file_path);
          }
          return {};
        });
    if (!batch_st.ok()) {
      return batch_st.error();
    }
    return paths;
  }

  Status grab_batch_async(std::vector<std::chrono::nanoseconds> timestamps,
                          GrabBatchItemCallback on_item, GrabBatchFinishCallback on_finish,
                          const MediaGrabOptions& options) {
    std::thread prev_thread;
    std::shared_ptr<RealClipDecodeSession> session;
    std::shared_ptr<hal::IRenderer> gpu_renderer;
    std::shared_ptr<MediaGrabBatchSignal> signal;
    std::vector<MediaBatchGroup> groups;
    GrabSize target_size{};
    bool force_reposition = true;
    std::uint64_t batch_epoch = 1;
    core::TokenId first_token_id = 1;
    const std::size_t requested_count = timestamps.size();

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_ || !open_status_.ok() || !session_) {
        return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
      }
      if (batch_running_ || timestamps.empty()) {
        return ErrorCode::invalid_argument;
      }
      target_size = resolve_grab_size(options.width, options.height, display_width_,
                                      display_height_, options.align_even);
      if (target_size.width == 0 || target_size.height == 0) {
        return ErrorCode::invalid_argument;
      }

      const GrabTolerance eff_tol = sanitize_tolerance(options.tolerance);
      groups = build_media_batch_groups(timestamps, duration_, eff_tol,
                                        session_->video_keyframes());
      current_epoch_ = epochs_.advance();
      batch_epoch = current_epoch_;
      force_reposition = !has_grabbed_ || groups.front().target.keyframe_only;
      first_token_id = next_token_id_;
      next_token_id_ += groups.size();

      session = session_;
      gpu_renderer = gpu_renderer_;
      signal = std::make_shared<MediaGrabBatchSignal>();
      active_batch_signal_ = signal;
      batch_running_ = true;
      prev_thread = std::move(batch_thread_);
    }

    if (prev_thread.joinable()) {
      prev_thread.join();
    }

    const bool last_was_keyframe = groups.back().target.keyframe_only;
    std::thread worker([this, session = std::move(session),
                        gpu_renderer = std::move(gpu_renderer), signal = std::move(signal),
                        groups = std::move(groups), target_size, options, force_reposition,
                        batch_epoch, first_token_id, requested_count, last_was_keyframe,
                        on_item = std::move(on_item), on_finish = std::move(on_finish)]() mutable {
      std::size_t completed_items = 0;
      std::size_t committed_groups = 0;

      const Status status = execute_batch_pipeline(
          session, gpu_renderer, groups, target_size, options, force_reposition, batch_epoch,
          first_token_id, signal, committed_groups,
          [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
            const std::size_t count = group.requests.size();
            for (std::size_t i = 0; i < count; ++i) {
              {
                std::lock_guard<std::mutex> lock(signal->mutex);
                if (signal->cancel_requested) {
                  return ErrorCode::cancelled;
                }
              }
              const GrabRequestSlot& slot = group.requests[i];
              GrabBatchItem item;
              item.request_index = slot.request_index;
              item.requested_pts = slot.requested_pts;
              if (i + 1U == count) {
                frame.expect_pts = slot.requested_pts;
                item.frame = std::move(frame);
              } else {
                GrabbedFrame copy = frame;
                copy.expect_pts = slot.requested_pts;
                item.frame = std::move(copy);
              }
              ++completed_items;
              if (on_item) {
                on_item(std::move(item));
              }
            }
            return {};
          });

      GrabBatchSummary summary;
      summary.status = status;
      summary.requested_count = requested_count;
      summary.completed_count = completed_items;
      summary.unique_decoded_count = committed_groups;

      {
        std::lock_guard<std::mutex> lock(mutex_);
        has_grabbed_ = status.ok() && !last_was_keyframe;
        active_batch_signal_.reset();
        batch_running_ = false;
      }

      if (on_finish) {
        on_finish(summary);
      }
    });

    {
      std::lock_guard<std::mutex> lock(mutex_);
      batch_thread_ = std::move(worker);
    }
    return {};
  }

  Status save_contact_sheet(std::string_view output_path,
                            const MediaContactSheetOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !open_status_.ok() || !session_ || encoders_.empty()) {
      return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
    }
    if (batch_running_ || output_path.empty() || options.columns == 0 || options.rows == 0) {
      return ErrorCode::invalid_argument;
    }

    std::vector<std::chrono::nanoseconds> sample_ts = options.timestamps;
    if (sample_ts.empty()) {
      const std::chrono::nanoseconds range_start =
          std::max(std::chrono::nanoseconds::zero(), options.start);
      const std::chrono::nanoseconds range_end =
          options.end > std::chrono::nanoseconds::zero() ? std::min(options.end, duration_)
                                                         : duration_;
      if (range_end <= range_start) {
        return ErrorCode::invalid_argument;
      }
      const std::size_t total_cells =
          static_cast<std::size_t>(options.columns) * static_cast<std::size_t>(options.rows);
      const std::chrono::nanoseconds last_valid =
          range_end - range_start > std::chrono::milliseconds(1)
              ? (range_end - std::chrono::milliseconds(1))
              : range_start;
      sample_ts.reserve(total_cells);
      for (std::size_t i = 0; i < total_cells; ++i) {
        const double frac =
            total_cells > 1 ? static_cast<double>(i) / static_cast<double>(total_cells - 1) : 0.0;
        const auto offset_ns = static_cast<std::int64_t>(
            std::llround(static_cast<double>((last_valid - range_start).count()) * frac));
        sample_ts.push_back(range_start + std::chrono::nanoseconds(offset_ns));
      }
    }

    const GrabSize cell_size = resolve_grab_size(options.cell_width, options.cell_height,
                                                 display_width_, display_height_,
                                                 /*align_even=*/false);
    if (cell_size.width == 0 || cell_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    const std::uint32_t cols = options.columns;
    const std::uint32_t rows = std::max<std::uint32_t>(
        options.rows, static_cast<std::uint32_t>((sample_ts.size() + cols - 1U) / cols));
    const std::uint32_t pad = options.padding;
    std::uint32_t sheet_w = cols * cell_size.width + (cols + 1U) * pad;
    std::uint32_t sheet_h = rows * cell_size.height + (rows + 1U) * pad;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      sheet_w = (sheet_w + 1U) & ~1U;
      sheet_h = (sheet_h + 1U) & ~1U;
    }

    std::vector<std::uint8_t> canvas(static_cast<std::size_t>(sheet_w) * sheet_h * 4U, 0);
    auto* words = reinterpret_cast<std::uint32_t*>(canvas.data());
    std::fill_n(words, static_cast<std::size_t>(sheet_w) * sheet_h, 0xFF181818U);

    const GrabTolerance eff_tol = sanitize_tolerance(options.tolerance);
    MediaGrabOptions cell_grab;
    cell_grab.width = cell_size.width;
    cell_grab.height = cell_size.height;
    cell_grab.fill_mode = options.fill_mode;
    cell_grab.tolerance = eff_tol;

    const Status batch_st = run_batch_pipeline_locked(
        sample_ts, cell_grab,
        [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
          const std::chrono::nanoseconds badge_pts =
              eff_tol.is_exact() ? group.effective_pts : frame.actual_pts;
          for (const GrabRequestSlot& slot : group.requests) {
            const std::size_t idx = slot.request_index;
            const auto col = static_cast<std::uint32_t>(idx % cols);
            const auto row = static_cast<std::uint32_t>(idx / cols);
            const std::uint32_t dst_x = pad + col * (cell_size.width + pad);
            const std::uint32_t dst_y = pad + row * (cell_size.height + pad);

            for (std::uint32_t y = 0; y < cell_size.height; ++y) {
              std::memcpy(
                  canvas.data() + (static_cast<std::size_t>(dst_y + y) * sheet_w + dst_x) * 4U,
                  frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride,
                  static_cast<std::size_t>(cell_size.width) * 4U);
            }
            if (options.draw_timecode) {
              detail::draw_timecode_badge(
                  canvas.data(), sheet_w, sheet_h, dst_x + 4U, dst_y + 4U,
                  cell_size.width > 8U ? cell_size.width - 8U : cell_size.width,
                  cell_size.height > 8U ? cell_size.height - 8U : cell_size.height,
                  detail::format_short_timecode(badge_pts));
            }
          }
          return {};
        });
    if (!batch_st.ok()) {
      return batch_st;
    }

    hal::ImageInput input;
    input.data = canvas.data();
    input.width = sheet_w;
    input.height = sheet_h;
    input.stride = sheet_w * 4U;
    input.format = hal::PixelFormat::bgra8;

    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.webp_quality = options.webp_quality;
    enc_opts.webp_lossless = options.webp_lossless;
    return detail::encode_image_to_file(encoders_, input, output_path, enc_opts);
  }

  Expected<std::vector<MediaKeyframeInfo>> save_keyframes(std::string_view output_dir,
                                                          std::string_view prefix,
                                                          const KeyframeFilterOptions& filter,
                                                          const MediaGrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !open_status_.ok() || !session_ || encoders_.empty()) {
      return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
    }
    if (batch_running_ || output_dir.empty() || filter.start < std::chrono::nanoseconds::zero() ||
        filter.min_interval < std::chrono::nanoseconds::zero()) {
      return ErrorCode::invalid_argument;
    }
    if (filter.end > std::chrono::nanoseconds::zero() && filter.end <= filter.start) {
      return ErrorCode::invalid_argument;
    }

    const std::vector<std::chrono::nanoseconds> kf_pts = collect_keyframe_timestamps_locked(filter);
    if (kf_pts.empty()) {
      return std::vector<MediaKeyframeInfo>{};
    }

    MediaGrabOptions grab_opts = options.grab;
    grab_opts.tolerance = GrabTolerance::keyframe_before();
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }

    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.webp_quality = options.webp_quality;
    enc_opts.webp_lossless = options.webp_lossless;
    enc_opts.color = options.color;

    const std::string ext = detail::image_format_extension(options.format);
    std::vector<MediaKeyframeInfo> results(kf_pts.size());

    const Status batch_st = run_batch_pipeline_locked(
        kf_pts, grab_opts,
        [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
          hal::ImageInput input;
          input.data = frame.pixels.data();
          input.width = frame.width;
          input.height = frame.height;
          input.stride = frame.stride;
          input.format = frame.format;

          for (const GrabRequestSlot& slot : group.requests) {
            char num_buf[32];
            std::snprintf(num_buf, sizeof(num_buf), "%04zu", slot.request_index);
            std::string file_path(output_dir);
            if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
              file_path.push_back('/');
            }
            file_path += prefix;
            file_path += num_buf;
            file_path += ext;

            if (const Status st =
                    detail::encode_image_to_file(encoders_, input, file_path, enc_opts);
                !st.ok()) {
              return st;
            }
            results[slot.request_index] =
                MediaKeyframeInfo{std::move(file_path), frame.actual_pts, frame.width,
                                  frame.height};
          }
          return {};
        });
    if (!batch_st.ok()) {
      return batch_st.error();
    }
    return results;
  }

 private:
  std::vector<std::chrono::nanoseconds> collect_keyframe_timestamps_locked(
      const KeyframeFilterOptions& filter) const {
    std::vector<std::chrono::nanoseconds> out;
    if (closed_ || !open_status_.ok() || !session_) {
      return out;
    }
    if (filter.start < std::chrono::nanoseconds::zero() ||
        filter.min_interval < std::chrono::nanoseconds::zero()) {
      return out;
    }
    if (filter.end > std::chrono::nanoseconds::zero() && filter.end <= filter.start) {
      return out;
    }
    const core::KeyframeIndex* index = session_->video_keyframes();
    if (index == nullptr || index->empty()) {
      return out;
    }
    const std::chrono::nanoseconds shift = estimate_keyframe_dts_to_pts_shift(index);
    std::optional<std::chrono::nanoseconds> last_emitted;
    for (const core::Keyframe& kf : index->entries()) {
      if (filter.max_frames > 0 && out.size() >= filter.max_frames) {
        break;
      }
      const std::chrono::nanoseconds kf_pts =
          std::max(std::chrono::nanoseconds::zero(), kf.pts + shift);
      if (kf_pts < filter.start) {
        continue;
      }
      if (filter.end > std::chrono::nanoseconds::zero() && kf_pts >= filter.end) {
        break;
      }
      if (last_emitted.has_value() && (kf_pts - *last_emitted) < filter.min_interval) {
        continue;
      }
      out.push_back(kf_pts);
      last_emitted = kf_pts;
    }
    return out;
  }

  Status open_internal(std::string_view media_path, MediaGrabberConfig config) {
    if (media_path.empty()) {
      return ErrorCode::invalid_argument;
    }
    if (config.backends != nullptr) {
      config.backends->copy_to(backends_);
    }

    gpu_renderer_ = try_create_gpu_color_renderer(backends_, config);
    encoders_ = detail::create_image_encoders(&backends_, config.preferred_image_encoder);
    if (encoders_.empty()) {
      return ErrorCode::not_ready;
    }

    const std::size_t threads = std::max<std::size_t>(1, config.worker_threads);
    pool_ = std::make_unique<core::ThreadPoolExecutor>(threads, "yacut-mgrab");
    io_exec_ = std::make_unique<core::SerialExecutor>(*pool_);
    decode_exec_ = std::make_unique<core::SerialExecutor>(*pool_);
    sink_exec_ = std::make_unique<core::SerialExecutor>(*pool_);

    const bool prefer_platform_buffer = (gpu_renderer_ != nullptr);
    session_ = std::make_shared<RealClipDecodeSession>(
        std::string(media_path), backends_, *io_exec_, *decode_exec_,
        /*fps_numerator=*/30, prefer_platform_buffer, /*probe_cache=*/nullptr);

    if (const Status opened = session_->open_container(); !opened.ok()) {
      return opened;
    }
    if (const Status configured = session_->configure_decoder(); !configured.ok()) {
      return configured;
    }

    DynamicDecodedPacket meta;
    session_->fill_meta(meta);
    const NormalizedDimensions dims = compute_normalized_dimensions(meta);
    if (dims.width == 0 || dims.height == 0) {
      return ErrorCode::container_open_failed;
    }
    display_width_ = dims.width;
    display_height_ = dims.height;
    duration_ = session_->duration();
    return {};
  }

  void teardown_resources() noexcept {
    if (session_) {
      session_->close();
      session_.reset();
    }
    if (gpu_renderer_) {
      gpu_renderer_->reset_pools();
      gpu_renderer_.reset();
    }
    encoders_.clear();
    sink_exec_.reset();
    decode_exec_.reset();
    io_exec_.reset();
    pool_.reset();
  }

  // 把单帧解码产物归一化为目标尺寸 BGRA8（默认纯 CPU SIMD；启用 GPU 时走 IColorConvertRenderer + readback）。
  core::Task<Expected<GrabbedFrame>> normalize_decoded_frame(
      const std::shared_ptr<RealClipDecodeSession>& session,
      const std::shared_ptr<hal::IRenderer>& gpu_renderer, core::FrameRef raw_frame,
      std::chrono::nanoseconds expect_pts, std::chrono::nanoseconds actual_pts,
      const GrabSize& target_size, const MediaGrabOptions& options, const core::VideoToken& token,
      std::vector<std::uint8_t>& norm_scratch, std::vector<std::uint8_t>& readback_scratch) {
    DynamicDecodedPacket pkt;
    session->fill_meta(pkt);
    pkt.raw_frame = std::move(raw_frame);
    if (!pkt.raw_frame.valid() || pkt.width == 0 || pkt.height == 0) {
      co_return ErrorCode::decode_failed;
    }

    const NormalizedDimensions dims = compute_normalized_dimensions(pkt);
    if (dims.width == 0 || dims.height == 0) {
      co_return ErrorCode::decode_failed;
    }

    core::FrameRef gpu_converted;
    if (gpu_renderer) {
      hal::IColorConvertRenderer* color_renderer = gpu_renderer->color_convert_renderer();
      const std::optional<hal::PixelFormat> gpu_fmt = hal_pixel_format_from_layout(pkt.layout);
      if (color_renderer != nullptr && gpu_fmt.has_value() &&
          color_renderer->supports_input(*gpu_fmt)) {
        co_await core::schedule_on(gpu_renderer->context().executor());
        if (token.cancelled()) {
          co_return ErrorCode::cancelled;
        }
        hal::ExternalTexture ext;
        ext.native_handle = pkt.raw_frame.payload();
        ext.kind = pkt.kind;
        ext.format = *gpu_fmt;
        ext.width = pkt.width;
        ext.height = pkt.height;
        ext.color = pkt.color;
        ext.owner = pkt.raw_frame;
        auto imported = gpu_renderer->context().import_texture(ext);
        if (imported) {
          hal::ColorConvertRequest req;
          req.input = std::move(imported.value().frame);
          req.output_width = dims.width;
          req.output_height = dims.height;
          req.output_format = hal::PixelFormat::bgra8;
          req.output_color = kWorkingColor;
          req.rotation_cw = pkt.rotation_cw;
          req.flip_horizontal = pkt.flip_horizontal;
          auto converted = co_await color_renderer->render(req, token);
          if (!converted) {
            co_return token.cancelled() ? ErrorCode::cancelled : ErrorCode::decode_failed;
          }
          gpu_converted = std::move(converted.value().frame);
        } else if (pkt.kind != hal::TextureKind::cpu_buffer) {
          co_return ErrorCode::decode_failed;
        }
      }
    }

    co_await core::schedule_on(*sink_exec_);
    if (token.cancelled()) {
      co_return ErrorCode::cancelled;
    }

    GrabbedFrame out;
    out.width = target_size.width;
    out.height = target_size.height;
    out.stride = target_size.width * 4U;
    out.format = hal::PixelFormat::bgra8;
    out.expect_pts = expect_pts;
    out.actual_pts = actual_pts;

    if (gpu_converted.valid()) {
      out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);
      hal::IGpuContext& gpu_ctx = gpu_renderer->context();
      if (dims.width == target_size.width && dims.height == target_size.height) {
        const hal::ReadbackTarget rb{out.pixels.data(), out.stride, dims.width, dims.height,
                                     hal::PixelFormat::bgra8};
        const Status st = gpu_ctx.readback(gpu_converted, rb);
        if (!st.ok()) {
          co_return st.error();
        }
      } else {
        readback_scratch.resize(static_cast<std::size_t>(dims.width) * dims.height * 4U);
        const hal::ReadbackTarget rb{readback_scratch.data(), 0, dims.width, dims.height,
                                     hal::PixelFormat::bgra8};
        const Status st = gpu_ctx.readback(gpu_converted, rb);
        if (!st.ok()) {
          co_return st.error();
        }
        detail::resample_bgra_frame(readback_scratch.data(), dims.width, dims.height,
                                    out.pixels.data(), target_size.width, target_size.height,
                                    options.fill_mode);
      }
      co_return out;
    }

    // 纯 CPU SIMD / 标量路径（默认）：与 ColorNormalizeOp 共享同一套色彩/SAR/旋转 SSOT。
    if (pkt.kind != hal::TextureKind::cpu_buffer) {
      co_return ErrorCode::decode_failed;
    }

    if (dims.width == target_size.width && dims.height == target_size.height) {
      std::uint32_t out_w = 0;
      std::uint32_t out_h = 0;
      const Status st = normalize_cpu_packet_to_bgra(pkt, kWorkingColor, out.pixels, out_w, out_h,
                                                     &norm_scratch);
      if (!st.ok()) {
        co_return st.error();
      }
      co_return out;
    }

    std::uint32_t norm_w = 0;
    std::uint32_t norm_h = 0;
    const Status st = normalize_cpu_packet_to_bgra(pkt, kWorkingColor, readback_scratch, norm_w,
                                                   norm_h, &norm_scratch);
    if (!st.ok()) {
      co_return st.error();
    }
    out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);
    detail::resample_bgra_frame(readback_scratch.data(), norm_w, norm_h, out.pixels.data(),
                                target_size.width, target_size.height, options.fill_mode);
    co_return out;
  }

  core::Task<Expected<GrabbedFrame>> grab_single_task(
      std::shared_ptr<RealClipDecodeSession> session, std::shared_ptr<hal::IRenderer> gpu_renderer,
      core::ClipDecodeOp op, core::VideoToken token, std::chrono::nanoseconds expect_pts,
      GrabSize target_size, MediaGrabOptions options, std::vector<std::uint8_t>* norm_scratch,
      std::vector<std::uint8_t>* readback_scratch) {
    co_await core::schedule_on(*decode_exec_);
    const core::VideoResult decoded = co_await session->decode(op, token, /*metrics=*/nullptr);
    if (decoded.status == core::ExecStatus::cancelled) {
      co_return ErrorCode::cancelled;
    }
    if (decoded.status != core::ExecStatus::ok || !decoded.frame.valid()) {
      co_return ErrorCode::decode_failed;
    }
    co_return co_await normalize_decoded_frame(session, gpu_renderer, decoded.frame, expect_pts,
                                               decoded.pts, target_size, options, token,
                                               *norm_scratch, *readback_scratch);
  }

  struct BatchTokenContext {
    const std::vector<MediaBatchGroup>* groups = nullptr;
    GrabSize target_size{};
    MediaGrabOptions options{};
    std::chrono::nanoseconds duration{0};
    std::vector<std::uint8_t>* norm_scratch = nullptr;
    std::vector<std::uint8_t>* readback_scratch = nullptr;
    std::size_t* out_committed_groups = nullptr;
    const std::function<Status(const MediaBatchGroup&, GrabbedFrame)>* on_group_frame = nullptr;
  };

  core::Task<void> run_batch_token_task(std::shared_ptr<RealClipDecodeSession> session,
                                        std::shared_ptr<hal::IRenderer> gpu_renderer,
                                        std::shared_ptr<MediaGrabBatchSignal> signal,
                                        const BatchTokenContext* ctx, std::size_t gidx,
                                        core::VideoToken token,
                                        core::TokenAdmission::Slot slot) {
    struct CompletionGuard {
      std::shared_ptr<MediaGrabBatchSignal> sig;
      core::TokenAdmission::Slot admission_slot;
      ~CompletionGuard() {
        admission_slot.release();
        {
          std::lock_guard<std::mutex> lock(sig->mutex);
          if (sig->in_flight > 0) {
            --sig->in_flight;
          }
        }
        sig->cv.notify_all();
      }
    } guard{signal, std::move(slot)};

    const MediaBatchGroup& group = (*ctx->groups)[gidx];
    const core::ClipDecodeOp op = make_decode_op(group.target.decode_pts, ctx->duration);
    const core::VideoResult decoded = co_await session->decode(op, token, /*metrics=*/nullptr);
    if (decoded.status == core::ExecStatus::cancelled) {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (!signal->failed) {
        signal->failed = true;
        signal->failure_status = ErrorCode::cancelled;
      }
      co_return;
    }
    if (decoded.status != core::ExecStatus::ok || !decoded.frame.valid()) {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (!signal->failed) {
        signal->failed = true;
        signal->failure_status = ErrorCode::decode_failed;
      }
      co_return;
    }

    Expected<GrabbedFrame> frame = co_await normalize_decoded_frame(
        session, gpu_renderer, decoded.frame, group.effective_pts, decoded.pts, ctx->target_size,
        ctx->options, token, *ctx->norm_scratch, *ctx->readback_scratch);

    // 此时已处于 sink_exec_ 串行上下文中，可安全复用 scratch 并按顺序触发外部回调。
    {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (signal->cancel_requested || signal->failed) {
        co_return;
      }
    }
    if (!frame) {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (!signal->failed) {
        signal->failed = true;
        signal->failure_status = frame.error();
      }
      co_return;
    }

    const Status cb_st = (*ctx->on_group_frame)(group, std::move(frame.value()));
    if (!cb_st.ok()) {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (!signal->failed) {
        signal->failed = true;
        signal->failure_status = cb_st;
      }
      co_return;
    }
    ++(*ctx->out_committed_groups);
    co_return;
  }

  Expected<GrabbedFrame> grab_locked(std::chrono::nanoseconds pts,
                                     const MediaGrabOptions& options) {
    if (closed_ || !open_status_.ok() || !session_) {
      return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
    }
    if (batch_running_) {
      return ErrorCode::invalid_argument;
    }
    if (pts < std::chrono::nanoseconds::zero()) {
      return ErrorCode::invalid_argument;
    }

    const std::chrono::nanoseconds effective_pts =
        (duration_ > std::chrono::nanoseconds::zero() && pts >= duration_)
            ? (duration_ - std::chrono::nanoseconds{1})
            : pts;

    const GrabSize target_size = resolve_grab_size(options.width, options.height, display_width_,
                                                   display_height_, options.align_even);
    if (target_size.width == 0 || target_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    const GrabTolerance eff_tol = sanitize_tolerance(options.tolerance);

    // 第 0 层（已解缓存直接命中）：仅对有限容差窗口启用（keyframe_before / nearest_keyframe
    // 明确要求落到关键帧，不复用先前缓存的任意非关键帧）。若重排窗口边界帧已落在容差闭区间内，
    // 复用当前代次免 seek / 免 flush / 零解码直接命中 ClipDecoder 缓存。
    const bool finite_tolerance =
        !eff_tol.is_exact() && eff_tol.before < std::chrono::nanoseconds::max() &&
        eff_tol.after < std::chrono::nanoseconds::max();
    bool cache_window_hit = false;
    ResolvedGrabTarget resolved{};
    if (finite_tolerance && has_grabbed_) {
      const std::chrono::nanoseconds lo = sat_sub_ns(effective_pts, eff_tol.before);
      const std::chrono::nanoseconds hi = sat_add_ns(effective_pts, eff_tol.after);
      const pipeline::DecodeCursorSnapshot cur = session_->cursor_snapshot();
      auto in_window = [lo, hi](std::chrono::nanoseconds v) noexcept { return v >= lo && v <= hi; };
      if (cur.active && cur.has_clip && !cur.reversed &&
          ((cur.earliest_cached_pts.has_value() && in_window(*cur.earliest_cached_pts)) ||
           (cur.last_decoded_pts.has_value() && in_window(*cur.last_decoded_pts)))) {
        cache_window_hit = true;
        resolved.decode_pts = effective_pts;
        resolved.keyframe_only = false;
        resolved.tolerance_before = eff_tol.before;
        resolved.tolerance_after = eff_tol.after;
      }
    }

    if (!cache_window_hit) {
      resolved = resolve_grab_target(effective_pts, eff_tol, session_->video_keyframes(),
                                     duration_);
      current_epoch_ = epochs_.advance();
      const bool force_reposition = !has_grabbed_ || resolved.keyframe_only;
      const core::ClipRequest req = make_clip_request(resolved.decode_pts, duration_);
      session_->quiesce();
      if (const Status positioned = session_->position_for_epoch(
              current_epoch_, req, core::ScrubHint{}, force_reposition);
          !positioned.ok()) {
        return positioned.error();
      }
      session_->reset_local_for_epoch(current_epoch_, resolved.decode_pts);
      session_->resume();
    }

    core::VideoToken token;
    token.context.id = next_token_id_++;
    token.context.epoch = current_epoch_;
    token.context.speed = 1.0;
    token.context.output_kind = core::OutputKind::export_;
    token.context.cancel = epochs_.view();
    token.context.clock = nullptr;
    token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
    token.timeline_ts = resolved.decode_pts;
    token.keyframe_only = resolved.keyframe_only;
    token.tolerance_before = resolved.tolerance_before;
    token.tolerance_after = resolved.tolerance_after;

    const core::ClipDecodeOp op = make_decode_op(resolved.decode_pts, duration_);
    std::vector<std::uint8_t> norm_scratch;
    std::vector<std::uint8_t> readback_scratch;

    Expected<GrabbedFrame> result = core::sync_wait(
        grab_single_task(session_, gpu_renderer_, op, token, pts, target_size, options,
                         &norm_scratch, &readback_scratch));
    if (result) {
      has_grabbed_ = !resolved.keyframe_only;
    }
    return result;
  }

  // 同 epoch 升序多槽流水批量抓帧核心：
  // - 仅在批次起点定位一次，随后以 4 槽 TokenAdmission 连续派发同 epoch Token；
  // - decode_exec_（串联 ClipDecoder::execution_lock_ + io_exec_ 预读）与 sink_exec_（归一化/缩放/编码/回调）
  //   并行重叠执行，实现零多轨开销的单视频批量流水线。
  Status execute_batch_pipeline(
      const std::shared_ptr<RealClipDecodeSession>& session,
      const std::shared_ptr<hal::IRenderer>& gpu_renderer,
      const std::vector<MediaBatchGroup>& groups, const GrabSize& target_size,
      const MediaGrabOptions& options, bool initial_force_reposition, std::uint64_t batch_epoch,
      core::TokenId first_token_id, const std::shared_ptr<MediaGrabBatchSignal>& signal,
      std::size_t& out_committed_groups,
      const std::function<Status(const MediaBatchGroup&, GrabbedFrame)>& on_group_frame) {
    out_committed_groups = 0;

    {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (signal->cancel_requested) {
        return ErrorCode::cancelled;
      }
    }

    const core::ClipRequest first_req =
        make_clip_request(groups.front().target.decode_pts, duration_);
    session->quiesce();
    if (const Status positioned = session->position_for_epoch(
            batch_epoch, first_req, core::ScrubHint{}, initial_force_reposition);
        !positioned.ok()) {
      return positioned;
    }
    session->reset_local_for_epoch(batch_epoch, first_req.source_ts);
    session->resume();

    std::vector<std::uint8_t> norm_scratch;
    std::vector<std::uint8_t> readback_scratch;
    BatchTokenContext ctx;
    ctx.groups = &groups;
    ctx.target_size = target_size;
    ctx.options = options;
    ctx.duration = duration_;
    ctx.norm_scratch = &norm_scratch;
    ctx.readback_scratch = &readback_scratch;
    ctx.out_committed_groups = &out_committed_groups;
    ctx.on_group_frame = &on_group_frame;

    core::TokenAdmission admission(kMediaGrabBatchAdmissionCapacity);
    Status run_error{};
    std::size_t issued = 0;
    while (issued < groups.size()) {
      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (signal->cancel_requested) {
          run_error = ErrorCode::cancelled;
          break;
        }
        if (signal->failed) {
          run_error = signal->failure_status;
          break;
        }
      }

      const ResolvedGrabTarget& target = groups[issued].target;
      core::VideoToken token;
      token.context.id = first_token_id + issued;
      token.context.epoch = batch_epoch;
      token.context.speed = 1.0;
      token.context.output_kind = core::OutputKind::export_;
      token.context.cancel = epochs_.view();
      token.context.clock = nullptr;
      token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
      token.timeline_ts = target.decode_pts;
      token.keyframe_only = target.keyframe_only;
      token.tolerance_before = target.tolerance_before;
      token.tolerance_after = target.tolerance_after;

      Expected<core::TokenAdmission::Slot> acquired = admission.try_acquire(token);
      if (!acquired) {
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->cv.wait_for(lock, std::chrono::milliseconds(5), [&] {
          return admission.available() > 0 || signal->failed || signal->cancel_requested;
        });
        continue;
      }
      const std::size_t gidx = issued++;

      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        ++signal->in_flight;
      }
      core::dispatch_on(*decode_exec_,
                        run_batch_token_task(session, gpu_renderer, signal, &ctx, gidx,
                                             std::move(token), std::move(acquired).value()));
    }

    if (!run_error.ok()) {
      epochs_.advance();
      session->abort_in_flight(/*permanent=*/false);
    }
    {
      std::unique_lock<std::mutex> lock(signal->mutex);
      signal->cv.wait(lock, [&] { return signal->in_flight == 0; });
      if (run_error.ok()) {
        if (signal->cancel_requested) {
          run_error = ErrorCode::cancelled;
        } else if (signal->failed) {
          run_error = signal->failure_status;
        }
      }
    }

    if (!run_error.ok()) {
      return run_error;
    }
    if (out_committed_groups != groups.size()) {
      return ErrorCode::decode_failed;
    }
    return {};
  }

  Status run_batch_pipeline_locked(
      const std::vector<std::chrono::nanoseconds>& timestamps, const MediaGrabOptions& options,
      const std::function<Status(const MediaBatchGroup&, GrabbedFrame)>& on_group_frame) {
    if (closed_ || !open_status_.ok() || !session_) {
      return open_status_.ok() ? ErrorCode::not_ready : open_status_.error();
    }
    if (batch_running_ || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    const GrabSize target_size = resolve_grab_size(options.width, options.height, display_width_,
                                                   display_height_, options.align_even);
    if (target_size.width == 0 || target_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    const GrabTolerance eff_tol = sanitize_tolerance(options.tolerance);
    const std::vector<MediaBatchGroup> groups =
        build_media_batch_groups(timestamps, duration_, eff_tol, session_->video_keyframes());
    current_epoch_ = epochs_.advance();
    const bool force_reposition = !has_grabbed_ || groups.front().target.keyframe_only;
    const core::TokenId first_token_id = next_token_id_;
    next_token_id_ += groups.size();

    auto signal = std::make_shared<MediaGrabBatchSignal>();
    std::size_t committed_groups = 0;
    const Status st = execute_batch_pipeline(session_, gpu_renderer_, groups, target_size, options,
                                             force_reposition, current_epoch_, first_token_id,
                                             signal, committed_groups, on_group_frame);
    has_grabbed_ = st.ok() && !groups.back().target.keyframe_only;
    return st;
  }

  mutable std::mutex mutex_;
  core::BackendRegistry backends_;
  std::unique_ptr<core::ThreadPoolExecutor> pool_;
  std::unique_ptr<core::SerialExecutor> io_exec_;
  std::unique_ptr<core::SerialExecutor> decode_exec_;
  std::unique_ptr<core::SerialExecutor> sink_exec_;
  std::shared_ptr<hal::IRenderer> gpu_renderer_;
  std::vector<std::unique_ptr<hal::IImageEncoder>> encoders_;
  std::shared_ptr<RealClipDecodeSession> session_;

  Status open_status_{ErrorCode::not_ready};
  std::uint32_t display_width_ = 0;
  std::uint32_t display_height_ = 0;
  std::chrono::nanoseconds duration_{0};

  core::EpochSource epochs_;
  std::uint64_t current_epoch_ = 1;
  core::TokenId next_token_id_ = 1;
  bool has_grabbed_ = false;
  bool closed_ = false;
  bool batch_running_ = false;
  std::shared_ptr<MediaGrabBatchSignal> active_batch_signal_;
  std::thread batch_thread_;
};

Expected<std::unique_ptr<MediaGrabber>> MediaGrabber::open(std::string_view media_path,
                                                           MediaGrabberConfig config) {
  auto impl = std::make_unique<Impl>(media_path, std::move(config));
  if (!impl->valid()) {
    return impl->status().error();
  }
  return std::unique_ptr<MediaGrabber>(new MediaGrabber(std::move(impl)));
}

MediaGrabber::MediaGrabber(std::string_view media_path, MediaGrabberConfig config)
    : impl_(std::make_unique<Impl>(media_path, std::move(config))) {}

MediaGrabber::MediaGrabber(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

MediaGrabber::~MediaGrabber() = default;
MediaGrabber::MediaGrabber(MediaGrabber&&) noexcept = default;
MediaGrabber& MediaGrabber::operator=(MediaGrabber&&) noexcept = default;

bool MediaGrabber::valid() const noexcept { return impl_ != nullptr && impl_->valid(); }

Status MediaGrabber::status() const noexcept {
  return impl_ != nullptr ? impl_->status() : Status(ErrorCode::not_ready);
}

bool MediaGrabber::using_gpu_renderer() const noexcept {
  return impl_ != nullptr && impl_->using_gpu_renderer();
}

bool MediaGrabber::batch_running() const noexcept {
  return impl_ != nullptr && impl_->batch_running();
}

std::uint32_t MediaGrabber::width() const noexcept {
  return impl_ != nullptr ? impl_->width() : 0U;
}

std::uint32_t MediaGrabber::height() const noexcept {
  return impl_ != nullptr ? impl_->height() : 0U;
}

std::chrono::nanoseconds MediaGrabber::duration() const noexcept {
  return impl_ != nullptr ? impl_->duration() : std::chrono::nanoseconds::zero();
}

Expected<GrabbedFrame> MediaGrabber::grab(std::chrono::nanoseconds pts,
                                          const MediaGrabOptions& options) {
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  return impl_->grab(pts, options);
}

Status MediaGrabber::save(std::chrono::nanoseconds pts, std::string_view output_path,
                          const MediaGrabSaveOptions& options) {
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  return impl_->save(pts, output_path, options);
}

Expected<std::vector<std::string>> MediaGrabber::save_batch(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
    std::string_view prefix, const MediaGrabSaveOptions& options) {
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  return impl_->save_batch(timestamps, output_dir, prefix, options);
}

Status MediaGrabber::grab_batch_async(std::vector<std::chrono::nanoseconds> timestamps,
                                      GrabBatchItemCallback on_item,
                                      GrabBatchFinishCallback on_finish,
                                      const MediaGrabOptions& options) {
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  return impl_->grab_batch_async(std::move(timestamps), std::move(on_item), std::move(on_finish),
                                 options);
}

Status MediaGrabber::cancel_batch() noexcept {
  if (!impl_) {
    return {};
  }
  return impl_->cancel_batch();
}

Status MediaGrabber::wait_batch() {
  if (!impl_) {
    return {};
  }
  return impl_->wait_batch();
}

Status MediaGrabber::save_contact_sheet(std::string_view output_path,
                                        const MediaContactSheetOptions& options) {
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  return impl_->save_contact_sheet(output_path, options);
}

std::vector<std::chrono::nanoseconds> MediaGrabber::keyframe_timestamps(
    const KeyframeFilterOptions& filter) const {
  if (!impl_) {
    return {};
  }
  return impl_->keyframe_timestamps(filter);
}

Expected<std::vector<MediaKeyframeInfo>> MediaGrabber::save_keyframes(
    std::string_view output_dir, std::string_view prefix, const KeyframeFilterOptions& filter,
    const MediaGrabSaveOptions& options) {
  if (!impl_) {
    return ErrorCode::not_ready;
  }
  return impl_->save_keyframes(output_dir, prefix, filter, options);
}

void MediaGrabber::close() noexcept {
  if (impl_) {
    impl_->close();
  }
}

}  // namespace yacut::editor
