// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/exporter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/core/runtime/token_pump.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/export_checkpoint.hpp"
#include "yacut/editor/export_committers.hpp"
#include "yacut/editor/export_remux.hpp"
#include "yacut/editor/export_subtitle.hpp"
#include "yacut/editor/export_wav.hpp"
#include "yacut/editor/editor_pipeline.hpp"
#include "yacut/ffmpeg/audio_encoder.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/ffmpeg/soft_video_encoder.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {
namespace {

constexpr std::size_t kExportAdmissionCapacity = 4;
constexpr std::chrono::nanoseconds kAudioInterleaveLead = std::chrono::milliseconds(200);

using core::atomic_replace_file;
using detail::align_even_min2;
using detail::round_to_even_min2;

bool resolve_target_dimensions(const ExportVideoOptions& video, std::uint32_t canvas_w,
                               std::uint32_t canvas_h, std::uint32_t& out_w,
                               std::uint32_t& out_h) noexcept {
  if (canvas_w == 0 || canvas_h == 0) {
    return false;
  }
  if (video.width == 0 && video.height == 0) {
    const ExportSize resolved = resolve_export_size(video.resolution_preset, canvas_w, canvas_h);
    if (resolved.width < 2 || resolved.height < 2) {
      return false;
    }
    out_w = resolved.width;
    out_h = resolved.height;
    return true;
  }
  if (video.width > 0 && video.height == 0) {
    if (video.width < 2 || (video.width & 1U) != 0U) {
      return false;
    }
    out_w = video.width;
    out_h = round_to_even_min2(static_cast<double>(video.width) * static_cast<double>(canvas_h) /
                               static_cast<double>(canvas_w));
    return true;
  }
  if (video.width == 0 && video.height > 0) {
    if (video.height < 2 || (video.height & 1U) != 0U) {
      return false;
    }
    out_h = video.height;
    out_w = round_to_even_min2(static_cast<double>(video.height) * static_cast<double>(canvas_w) /
                               static_cast<double>(canvas_h));
    return true;
  }
  if (video.width < 2 || video.height < 2 || (video.width & 1U) != 0U ||
      (video.height & 1U) != 0U) {
    return false;
  }
  out_w = video.width;
  out_h = video.height;
  return true;
}

std::filesystem::path make_staging_path(const std::filesystem::path& output_path) {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  std::filesystem::path staged = output_path;
  staged += ".mf_" + std::to_string(seq) + ".part";
  return staged;
}

struct ExportTokenSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  core::Status failure_status{};
};

core::Task<void> run_export_video_token(std::shared_ptr<EditorPipeline> graph,
                                        std::shared_ptr<ExportTokenSignal> signal,
                                        core::VideoToken token,
                                        core::TokenAdmission::Slot slot) {
  const core::VideoResult result = co_await graph->video().execute(token);
  slot.release();
  // 在递减 in_flight 唤醒导出线程之前释放 EditorPipeline，避免 ~EditorPipeline() 在工作线程晚于
  // ~EditorRuntime() 析构成员运行。
  graph.reset();
  {
    std::lock_guard<std::mutex> lock(signal->mutex);
    if (result.status == core::ExecStatus::failed && !signal->failed) {
      signal->failed = true;
      signal->failure_status = core::ErrorCode::encode_failed;
    }
    if (signal->in_flight > 0) {
      --signal->in_flight;
    }
  }
  signal->cv.notify_all();
  co_return;
}

std::filesystem::path make_segment_path(const std::filesystem::path& staging_dir,
                                        std::size_t seg_index,
                                        std::string_view container_format) {
  std::string ext = ".mp4";
  if (container_format == "mov") {
    ext = ".mov";
  } else if (container_format == "mkv" || container_format == "matroska") {
    ext = ".mkv";
  } else if (container_format == "webm") {
    ext = ".webm";
  }
  char name[32]{};
  std::snprintf(name, sizeof(name), "seg_%03zu", seg_index);
  return staging_dir / (std::string(name) + ext);
}

std::uint64_t compute_total_video_frames(core::RationalFps export_fps,
                                         std::chrono::nanoseconds export_duration) noexcept {
  std::uint64_t total_frames = 0;
  while (export_fps.timestamp(total_frames) < export_duration) {
    ++total_frames;
  }
  return total_frames == 0U ? 1U : total_frames;
}

// 分段续导期间的无损 PCM 音频暂存提交器：按管线原生交错 f32 逐块追加写盘，
// 零重采样/限幅/AAC priming 状态跨段残留，最终合并阶段一次性连续编码。
class PcmStagingCommitter final : public core::IAudioCommitter {
 public:
  PcmStagingCommitter(std::fstream& out, std::uint32_t channels, std::uint64_t& written_frames)
      : out_(out), channels_(channels), written_frames_(written_frames) {}

  core::Status commit(const core::AudioRequest&, std::span<const float> interleaved_pcm,
                      std::size_t frames) override {
    if (frames == 0U || interleaved_pcm.empty()) {
      return {};
    }
    const std::size_t expected_samples = frames * static_cast<std::size_t>(channels_);
    if (interleaved_pcm.size() < expected_samples) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t bytes = expected_samples * sizeof(float);
    out_.write(reinterpret_cast<const char*>(interleaved_pcm.data()),
               static_cast<std::streamsize>(bytes));
    if (!out_.good()) {
      return core::ErrorCode::container_write_failed;
    }
    written_frames_ += static_cast<std::uint64_t>(frames);
    return {};
  }

  core::Status flush_disk() {
    out_.flush();
    return out_.good() ? core::Status{} : core::Status(core::ErrorCode::container_write_failed);
  }

 private:
  std::fstream& out_;
  std::uint32_t channels_ = 2;
  std::uint64_t& written_frames_;
};

std::unique_ptr<hal::IVideoEncoder> try_create_registered_video_encoder(
    const core::BackendRegistry& backends, std::string_view name,
    const hal::VideoEncoderConfig& base_cfg, core::Status& last_status) {
  core::Expected<std::unique_ptr<core::Backend>> created =
      backends.create(core::BackendKind::encoder, name);
  if (!created || !created.value()) {
    last_status = created ? core::ErrorCode::backend_creation_failed : created.error();
    return nullptr;
  }
  auto* backend = dynamic_cast<hal::VideoEncoderBackend*>(created.value().get());
  if (backend == nullptr) {
    last_status = core::ErrorCode::backend_creation_failed;
    return nullptr;
  }
  std::unique_ptr<hal::IVideoEncoder> enc = backend->take_encoder();
  if (!enc) {
    last_status = core::ErrorCode::backend_creation_failed;
    return nullptr;
  }
  hal::VideoEncoderConfig cfg = base_cfg;
  cfg.selected_capabilities = enc->query_capabilities();
  last_status = enc->configure(cfg);
  if (!last_status.ok()) {
    return nullptr;
  }
  return enc;
}

std::unique_ptr<hal::IVideoEncoder> create_configured_video_encoder(
    const core::BackendRegistry& backends, const ExportVideoOptions& opts,
    const hal::VideoEncoderConfig& base_cfg, core::Status& out_status) {
  std::unique_ptr<hal::IVideoEncoder> encoder;
  core::Status last_hw_status{};
  if (!opts.preferred_backend.empty()) {
    encoder = try_create_registered_video_encoder(backends, opts.preferred_backend, base_cfg,
                                                  last_hw_status);
  } else {
    for (const core::BackendInfo& info : backends.available(core::BackendKind::encoder)) {
      encoder =
          try_create_registered_video_encoder(backends, info.name, base_cfg, last_hw_status);
      if (encoder) {
        break;
      }
    }
  }
  if (encoder) {
    out_status = {};
    return encoder;
  }
  if (!opts.allow_software_fallback) {
    out_status =
        last_hw_status.ok() ? core::Status(core::ErrorCode::unsupported_format) : last_hw_status;
    return nullptr;
  }
  auto fallback = std::make_unique<ffmpeg::FFmpegSoftVideoEncoder>();
  hal::VideoEncoderConfig cfg = base_cfg;
  cfg.selected_capabilities = fallback->query_capabilities();
  out_status = fallback->configure(cfg);
  if (!out_status.ok()) {
    return nullptr;
  }
  return fallback;
}

struct VideoSinkDetachGuard {
  EditorPipeline* graph = nullptr;
  ~VideoSinkDetachGuard() {
    if (graph != nullptr) {
      graph->video().detach_sink();
    }
  }
};

}  // namespace

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept {
  if (canvas_width == 0 || canvas_height == 0) {
    return ExportSize{0, 0};
  }
  std::uint32_t short_edge = 0;
  switch (preset) {
    case ResolutionPreset::match_canvas:
      return ExportSize{align_even_min2(canvas_width), align_even_min2(canvas_height)};
    case ResolutionPreset::p480:
      short_edge = 480;
      break;
    case ResolutionPreset::p720:
      short_edge = 720;
      break;
    case ResolutionPreset::p1080:
      short_edge = 1080;
      break;
    case ResolutionPreset::p1440_2k:
      short_edge = 1440;
      break;
    case ResolutionPreset::p2160_4k:
      short_edge = 2160;
      break;
  }
  if (canvas_width >= canvas_height) {
    const std::uint32_t w = round_to_even_min2(static_cast<double>(short_edge) *
                                               static_cast<double>(canvas_width) /
                                               static_cast<double>(canvas_height));
    return ExportSize{w, short_edge};
  }
  const std::uint32_t h = round_to_even_min2(static_cast<double>(short_edge) *
                                             static_cast<double>(canvas_height) /
                                             static_cast<double>(canvas_width));
  return ExportSize{short_edge, h};
}

class YACutExporter::Impl {
 public:
  ~Impl() {
    static_cast<void>(cancel());
    join_worker();
  }

  void set_progress_callback(ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    progress_callback_ = std::move(callback);
  }

  bool active() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
  }

  bool running() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_.state == ExportState::running;
  }

  ExportSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
  }

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<EditorPipeline> graph,
                        EditorContent content, ExportConfig config, std::uint64_t epoch,
                        std::string draft_context_hash,
                        std::vector<std::string> extra_external_paths) {
    if (!runtime || !graph) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.output_path.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.video.enabled && !config.audio.enabled) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.video.enabled) {
      const core::RationalFps video_fps = config.video.fps.value_or(runtime->fps);
      if (!video_fps.valid()) {
        return core::ErrorCode::invalid_argument;
      }
      config.video.fps = video_fps;
      std::uint32_t tw = 0;
      std::uint32_t th = 0;
      if (!resolve_target_dimensions(config.video, content.canvas_width, content.canvas_height, tw,
                                     th)) {
        return core::ErrorCode::invalid_argument;
      }
    }
    if (content.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }

    const std::chrono::nanoseconds in_ts =
        std::clamp(config.export_in, std::chrono::nanoseconds::zero(), content.duration);
    const std::chrono::nanoseconds out_ts =
        (config.export_out > std::chrono::nanoseconds::zero())
            ? std::clamp(config.export_out, in_ts, content.duration)
            : content.duration;
    if (out_ts <= in_ts) {
      return core::ErrorCode::invalid_argument;
    }

    join_worker();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      runtime_ = std::move(runtime);
      graph_ = std::move(graph);
      content_ = std::move(content);
      config_ = std::move(config);
      draft_context_hash_ = std::move(draft_context_hash);
      extra_external_paths_ = std::move(extra_external_paths);
      export_in_ = in_ts;
      export_out_ = out_ts;
      epoch_ = epoch;
      active_ = true;
      cancel_requested_.store(false, std::memory_order_release);
      pause_requested_.store(false, std::memory_order_release);
      stop_requested_.store(false, std::memory_order_release);
      resume_checkpoint_.reset();
      paused_checkpoint_.reset();

      ExportSnapshot fresh;
      fresh.state = ExportState::idle;
      fresh.draft_duration = content_.duration;
      fresh.export_duration = out_ts - in_ts;
      fresh.exported_pts = in_ts;
      snapshot_ = std::move(fresh);
    }
    return {};
  }

  void update_draft_context(EditorContent content, std::string draft_context_hash,
                            std::vector<std::string> extra_external_paths) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || snapshot_.state == ExportState::running) {
      return;
    }
    content_ = std::move(content);
    draft_context_hash_ = std::move(draft_context_hash);
    extra_external_paths_ = std::move(extra_external_paths);
  }

  core::Status deactivate() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
    }
    join_worker();
    std::shared_ptr<EditorPipeline> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_ = false;
      graph = std::move(graph_);
      runtime_.reset();
      draft_context_hash_.clear();
      extra_external_paths_.clear();
    }
    if (graph) {
      graph->video().detach_sink();
      if (graph->audio() != nullptr) {
        graph->audio()->detach_sink();
      }
    }
    return {};
  }

  core::Status start(ProgressCallback on_progress) {
    // 若上一轮已完成/取消但尚未回收旧线程，先在锁外安全 join 再持锁发布新线程。
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) {
        return core::ErrorCode::not_ready;
      }
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      if (worker_id_ == std::this_thread::get_id()) {
        return core::ErrorCode::invalid_argument;
      }
    }
    join_worker();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) {
        return core::ErrorCode::not_ready;
      }
      if (snapshot_.state == ExportState::running || worker_.joinable() || joining_) {
        return core::ErrorCode::invalid_argument;
      }
      if (on_progress) {
        progress_callback_ = std::move(on_progress);
      }
      cancel_requested_.store(false, std::memory_order_release);
      pause_requested_.store(false, std::memory_order_release);
      stop_requested_.store(false, std::memory_order_release);
      resume_checkpoint_.reset();
      paused_checkpoint_.reset();
      snapshot_.state = ExportState::running;
      snapshot_.committed_frames = 0;
      snapshot_.bytes_written = 0;
      snapshot_.exported_pts = export_in_;
      snapshot_.progress = 0.0;
      snapshot_.error = {};
      try {
        worker_ = std::thread([this] { run_export(); });
        worker_id_ = worker_.get_id();
      } catch (...) {
        snapshot_.state = ExportState::failed;
        snapshot_.error = core::ErrorCode::backend_creation_failed;
        worker_id_ = std::thread::id{};
        return core::ErrorCode::backend_creation_failed;
      }
    }
    return {};
  }

  core::Expected<ExportCheckpoint> pause_and_checkpoint() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_ || snapshot_.state != ExportState::running) {
        return core::ErrorCode::not_ready;
      }
      if (worker_id_ == std::this_thread::get_id()) {
        return core::ErrorCode::invalid_argument;
      }
      if (cancel_requested_.load(std::memory_order_acquire)) {
        return core::ErrorCode::cancelled;
      }
      pause_requested_.store(true, std::memory_order_release);
      stop_requested_.store(true, std::memory_order_release);
    }
    join_worker();
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.state == ExportState::paused && paused_checkpoint_.has_value()) {
      return *paused_checkpoint_;
    }
    if (snapshot_.state == ExportState::cancelled) {
      return core::ErrorCode::cancelled;
    }
    if (!snapshot_.error.ok()) {
      return snapshot_.error.error();
    }
    return core::ErrorCode::not_ready;
  }

  core::Status start_from_checkpoint(const ExportCheckpoint& checkpoint,
                                     ProgressCallback on_progress) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) {
        return core::ErrorCode::not_ready;
      }
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      if (worker_id_ == std::this_thread::get_id()) {
        return core::ErrorCode::invalid_argument;
      }
    }
    join_worker();

    std::uint64_t total_frames = 0;
    std::chrono::nanoseconds initial_pts{0};
    double initial_progress = 0.0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) {
        return core::ErrorCode::not_ready;
      }
      if (snapshot_.state == ExportState::running || worker_.joinable() || joining_) {
        return core::ErrorCode::invalid_argument;
      }
      const core::Status valid_st = validate_checkpoint_locked(checkpoint, total_frames,
                                                               initial_pts, initial_progress);
      if (!valid_st.ok()) {
        return valid_st;
      }
      if (on_progress) {
        progress_callback_ = std::move(on_progress);
      }
      cancel_requested_.store(false, std::memory_order_release);
      pause_requested_.store(false, std::memory_order_release);
      stop_requested_.store(false, std::memory_order_release);
      resume_checkpoint_ = checkpoint;
      paused_checkpoint_.reset();
      snapshot_.state = ExportState::running;
      snapshot_.committed_frames = checkpoint.next_video_frame_index;
      snapshot_.total_frames = total_frames;
      snapshot_.bytes_written = 0;
      snapshot_.exported_pts = initial_pts;
      snapshot_.progress = initial_progress;
      snapshot_.error = {};
      try {
        worker_ = std::thread([this] { run_export(); });
        worker_id_ = worker_.get_id();
      } catch (...) {
        snapshot_.state = ExportState::failed;
        snapshot_.error = core::ErrorCode::backend_creation_failed;
        worker_id_ = std::thread::id{};
        return core::ErrorCode::backend_creation_failed;
      }
    }
    return {};
  }

  core::Status cancel() {
    std::shared_ptr<EditorPipeline> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state != ExportState::running) {
        return {};
      }
      cancel_requested_.store(true, std::memory_order_release);
      stop_requested_.store(true, std::memory_order_release);
      graph = graph_;
    }
    epochs_.advance();
    if (graph) {
      graph->abort_in_flight(/*permanent=*/false);
    }
    return wait();
  }

  core::Status wait() {
    join_worker();
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.state == ExportState::completed || snapshot_.state == ExportState::paused) {
      return {};
    }
    if (snapshot_.state == ExportState::cancelled) {
      return core::ErrorCode::cancelled;
    }
    if (!snapshot_.error.ok()) {
      return snapshot_.error;
    }
    return {};
  }

 private:
  // NOLINTNEXTLINE(bugprone-exception-escape) — EditorContent contains MSVC std::unordered_map
  struct RunContext {
    std::shared_ptr<EditorRuntime> runtime;
    std::shared_ptr<EditorPipeline> graph;
    EditorContent content;
    ExportConfig config;
    std::string draft_context_hash;
    std::vector<std::string> extra_external_paths;
    std::chrono::nanoseconds export_in{0};
    std::chrono::nanoseconds export_out{0};
    std::chrono::nanoseconds export_duration{0};
    std::filesystem::path output_path;
    std::filesystem::path staged_path;
    std::uint64_t run_epoch = 1;
    bool has_video = false;
    bool has_audio = false;
    std::optional<ExportCheckpoint> resume_checkpoint;
  };

  void join_worker() {
    std::thread to_join;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (worker_id_ == std::this_thread::get_id()) {
        return;
      }
      if (worker_.joinable()) {
        to_join = std::move(worker_);
        joining_ = true;
      } else if (joining_) {
        worker_cv_.wait(lock, [this] { return !joining_; });
        return;
      } else {
        return;
      }
    }
    struct JoinGuard {
      std::mutex& m;
      std::condition_variable& cv;
      bool& flag;
      std::thread::id& id;
      ~JoinGuard() {
        {
          std::lock_guard<std::mutex> lk(m);
          id = std::thread::id{};
          flag = false;
        }
        cv.notify_all();
      }
    } guard{mutex_, worker_cv_, joining_, worker_id_};
    if (to_join.joinable()) {
      to_join.join();
    }
  }

  void notify_progress(const ExportSnapshot& snap) {
    ProgressCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snapshot_ = snap;
      cb = progress_callback_;
    }
    if (cb) {
      cb(snap);
    }
  }

  void report_audio_progress(std::chrono::nanoseconds exported_pts, double progress,
                             bool has_progress) {
    ExportSnapshot snap = snapshot();
    snap.exported_pts = exported_pts;
    if (has_progress) {
      snap.progress = progress;
    }
    notify_progress(snap);
  }

  void finish_with(ExportState state, core::Status error, std::uint64_t bytes_written = 0,
                   bool force_complete_progress = false) {
    ExportSnapshot snap;
    ProgressCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snapshot_.state = state;
      snapshot_.error = error;
      if (bytes_written > 0) {
        snapshot_.bytes_written = bytes_written;
      }
      if (force_complete_progress) {
        snapshot_.exported_pts = export_out_;
        snapshot_.progress = 1.0;
      }
      snap = snapshot_;
      cb = progress_callback_;
    }
    if (cb) {
      cb(snap);
    }
  }

  RunContext capture_run_context() {
    RunContext ctx;
    std::uint64_t base_epoch = 1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ctx.runtime = runtime_;
      ctx.graph = graph_;
      ctx.content = content_;
      ctx.config = config_;
      ctx.draft_context_hash = draft_context_hash_;
      ctx.extra_external_paths = extra_external_paths_;
      ctx.export_in = export_in_;
      ctx.export_out = export_out_;
      ctx.resume_checkpoint = resume_checkpoint_;
      base_epoch = epoch_;
    }
    ctx.export_duration = ctx.export_out - ctx.export_in;
    ctx.output_path = core::utf8_to_path(ctx.config.output_path);
    ctx.staged_path = make_staging_path(ctx.output_path);
    if (ctx.output_path.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(ctx.output_path.parent_path(), ec);
    }
    ctx.run_epoch = std::max<std::uint64_t>(base_epoch, epochs_.current() + 1);
    while (epochs_.current() < ctx.run_epoch) {
      epochs_.advance();
    }
    ctx.has_video = ctx.config.video.enabled;
    ctx.has_audio = ctx.config.audio.enabled && ctx.graph->audio() != nullptr &&
                    ctx.graph->audio()->has_tracks();
    return ctx;
  }

  core::Status validate_checkpoint_locked(const ExportCheckpoint& cp, std::uint64_t& out_total_frames,
                                          std::chrono::nanoseconds& out_initial_pts,
                                          double& out_initial_progress) const {
    if (!cp.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    if (!runtime_ || !graph_) {
      return core::ErrorCode::not_ready;
    }
    if (core::utf8_to_path(cp.output_path) != core::utf8_to_path(config_.output_path)) {
      return core::ErrorCode::invalid_argument;
    }
    if (cp.export_in != export_in_ || cp.export_out != export_out_) {
      return core::ErrorCode::invalid_argument;
    }

    const bool has_video = config_.video.enabled;
    const bool has_audio = config_.audio.enabled && graph_->audio() != nullptr &&
                           graph_->audio()->has_tracks();
    const core::RationalFps video_fps = config_.video.fps.value_or(runtime_->fps);

    std::uint32_t target_w = 0;
    std::uint32_t target_h = 0;
    if (has_video) {
      if (!video_fps.valid() ||
          !resolve_target_dimensions(config_.video, content_.canvas_width, content_.canvas_height,
                                     target_w, target_h)) {
        return core::ErrorCode::invalid_argument;
      }
    }

    const std::string expected_fp = detail::compute_export_fingerprint(
        draft_context_hash_, content_, config_, export_in_, export_out_, video_fps, target_w,
        target_h, has_audio, extra_external_paths_);
    if (cp.draft_fingerprint != expected_fp) {
      return core::ErrorCode::invalid_argument;
    }

    if (cp.config.container_format != config_.container.format ||
        cp.config.video_enabled != has_video || cp.config.has_audio_stream != has_audio) {
      return core::ErrorCode::invalid_argument;
    }
    if (has_video) {
      if (cp.config.video_codec != config_.video.codec ||
          cp.config.video_profile != config_.video.profile ||
          cp.config.video_width != target_w || cp.config.video_height != target_h ||
          cp.config.video_fps != video_fps) {
        return core::ErrorCode::invalid_argument;
      }
    }

    const std::chrono::nanoseconds export_duration = export_out_ - export_in_;
    out_total_frames = has_video ? compute_total_video_frames(video_fps, export_duration) : 0U;
    if (has_video && cp.next_video_frame_index > out_total_frames) {
      return core::ErrorCode::invalid_argument;
    }
    if (!has_video && (!cp.segment_paths.empty() || cp.next_video_frame_index > 0U)) {
      return core::ErrorCode::invalid_argument;
    }

    std::error_code ec;
    for (const std::string& seg_utf8 : cp.segment_paths) {
      const std::filesystem::path seg_path = core::utf8_to_path(seg_utf8);
      if (!std::filesystem::is_regular_file(seg_path, ec) || ec) {
        return core::ErrorCode::container_open_failed;
      }
      const std::uint64_t sz = static_cast<std::uint64_t>(std::filesystem::file_size(seg_path, ec));
      if (ec || sz == 0U) {
        return core::ErrorCode::container_open_failed;
      }
    }

    if (has_audio) {
      const core::AudioFormat afmt = graph_->audio()->format();
      const auto resolved_audio = detail::resolve_audio_output_format(config_.audio, afmt);
      if (!resolved_audio) {
        return resolved_audio.error();
      }
      if (cp.config.audio_codec != detail::to_hal_audio_codec(config_.audio.codec) ||
          cp.config.audio_sample_rate != resolved_audio.value().sample_rate ||
          cp.config.audio_channel_count != resolved_audio.value().layout.channels ||
          cp.config.audio_source_sample_rate != afmt.sample_rate ||
          cp.config.audio_source_channels != afmt.channel_count) {
        return core::ErrorCode::invalid_argument;
      }
      const std::int64_t start_sample = core::time_to_sample(export_in_, afmt.sample_rate);
      const std::int64_t end_sample = core::time_to_sample(export_out_, afmt.sample_rate);
      if (cp.next_audio_sample < start_sample || cp.next_audio_sample > end_sample) {
        return core::ErrorCode::invalid_argument;
      }
      if (cp.audio_pcm_frames != static_cast<std::uint64_t>(cp.next_audio_sample - start_sample)) {
        return core::ErrorCode::invalid_argument;
      }
      if (cp.audio_pcm_frames > 0U) {
        const std::filesystem::path pcm_path = core::utf8_to_path(cp.audio_pcm_path);
        if (!std::filesystem::is_regular_file(pcm_path, ec) || ec) {
          return core::ErrorCode::container_open_failed;
        }
        const std::uint64_t expected_bytes =
            cp.audio_pcm_frames * static_cast<std::uint64_t>(afmt.channel_count) * sizeof(float);
        const std::uint64_t actual_bytes =
            static_cast<std::uint64_t>(std::filesystem::file_size(pcm_path, ec));
        // 允许 actual_bytes > expected_bytes（上次续导中途崩溃/Jetsam 追加但尚未更新断点），
        // 启动续导时会将其截断回 expected_bytes；仅拒绝截断损坏（actual_bytes < expected_bytes）。
        if (ec || actual_bytes < expected_bytes) {
          return core::ErrorCode::container_read_failed;
        }
      }
    }

    if (has_video) {
      out_initial_pts =
          std::min(export_out_, export_in_ + video_fps.timestamp(cp.next_video_frame_index));
      out_initial_progress =
          export_duration.count() > 0
              ? std::clamp(static_cast<double>((out_initial_pts - export_in_).count()) /
                               static_cast<double>(export_duration.count()),
                           0.0, 0.99)
              : 0.0;
    } else if (has_audio) {
      const core::AudioFormat afmt = graph_->audio()->format();
      out_initial_pts =
          std::min(export_out_, core::sample_to_time(cp.next_audio_sample, afmt.sample_rate));
      out_initial_progress =
          export_duration.count() > 0
              ? std::clamp(static_cast<double>((out_initial_pts - export_in_).count()) /
                               static_cast<double>(export_duration.count()),
                           0.0, 0.99)
              : 0.0;
    } else {
      out_initial_pts = export_in_;
      out_initial_progress = 0.0;
    }
    return {};
  }

  ExportCheckpoint build_checkpoint(
      const RunContext& run, std::uint32_t target_w, std::uint32_t target_h,
      core::RationalFps export_fps, std::uint64_t next_video_frame_index,
      std::uint64_t total_video_frames, std::int64_t next_audio_sample,
      std::uint64_t audio_pcm_frames, std::optional<double> measured_lufs,
      const std::filesystem::path& staging_dir, std::vector<std::string> segment_paths,
      std::vector<std::uint64_t> segment_frame_counts,
      const std::filesystem::path& audio_pcm_path) const {
    ExportCheckpoint cp;
    cp.schema_version = ExportCheckpoint::kCurrentSchemaVersion;
    cp.output_path = run.config.output_path;
    cp.staging_dir = core::path_to_utf8(staging_dir);
    cp.draft_fingerprint = detail::compute_export_fingerprint(
        run.draft_context_hash, run.content, run.config, run.export_in, run.export_out, export_fps,
        target_w, target_h, run.has_audio, run.extra_external_paths);

    cp.config.container_format = run.config.container.format;
    cp.config.fast_start = run.config.container.fast_start;
    cp.config.video_enabled = run.has_video;
    cp.config.video_codec = run.config.video.codec;
    cp.config.video_profile = run.config.video.profile;
    cp.config.video_width = target_w;
    cp.config.video_height = target_h;
    cp.config.video_fps = export_fps;
    cp.config.video_color = run.config.video.color;
    cp.config.preserve_alpha = run.config.video.preserve_alpha ||
                               run.config.video.profile == hal::VideoProfile::prores_4444 ||
                               run.config.video.profile == hal::VideoProfile::prores_4444_xq;
    cp.config.audio_enabled = run.config.audio.enabled;
    cp.config.has_audio_stream = run.has_audio;
    cp.config.audio_codec = detail::to_hal_audio_codec(run.config.audio.codec);
    cp.config.audio_bitrate_bps = run.config.audio.bitrate_bps;
    cp.config.target_lufs = run.config.audio.target_lufs;
    cp.config.true_peak_limit_dbtp = run.config.audio.true_peak_limit_dbtp;
    if (run.has_audio && run.graph->audio() != nullptr) {
      const core::AudioFormat afmt = run.graph->audio()->format();
      cp.config.audio_source_sample_rate = afmt.sample_rate;
      cp.config.audio_source_channels = afmt.channel_count;
      if (const auto resolved = detail::resolve_audio_output_format(run.config.audio, afmt);
          resolved.has_value()) {
        cp.config.audio_sample_rate = resolved.value().sample_rate;
        cp.config.audio_channel_count = resolved.value().layout.channels;
        cp.config.audio_channel_layout = resolved.value().layout;
      }
    }

    cp.next_video_frame_index = next_video_frame_index;
    cp.total_video_frames = total_video_frames;
    cp.next_audio_sample = next_audio_sample;
    cp.audio_pcm_frames = audio_pcm_frames;
    cp.measured_lufs = measured_lufs;
    cp.segment_paths = std::move(segment_paths);
    cp.segment_frame_counts = std::move(segment_frame_counts);
    cp.audio_pcm_path = audio_pcm_path.empty() ? std::string{} : core::path_to_utf8(audio_pcm_path);
    cp.export_in = run.export_in;
    cp.export_out = run.export_out;
    return cp;
  }

  core::Status setup_video_encoder(const RunContext& run, std::uint32_t& target_w,
                                   std::uint32_t& target_h, std::string& active_backend,
                                   std::unique_ptr<hal::IVideoEncoder>& out_encoder,
                                   bool force_closed_gop = false) const {
    if (!resolve_target_dimensions(run.config.video, run.content.canvas_width,
                                   run.content.canvas_height, target_w, target_h)) {
      return core::ErrorCode::invalid_argument;
    }
    hal::VideoEncoderConfig enc_cfg;
    enc_cfg.codec = run.config.video.codec;
    enc_cfg.width = target_w;
    enc_cfg.height = target_h;
    const core::RationalFps video_fps = run.config.video.fps.value_or(run.runtime->fps);
    enc_cfg.fps_numerator = video_fps.num;
    enc_cfg.fps_denominator = video_fps.den;
    enc_cfg.bitrate = run.config.video.rate_control.target_bitrate_bps;
    enc_cfg.max_bitrate = run.config.video.rate_control.max_bitrate_bps;
    enc_cfg.input_color = run.config.video.color;
    enc_cfg.hdr_metadata = run.config.video.hdr_metadata;
    enc_cfg.profile = run.config.video.profile;
    enc_cfg.speed_preset = run.config.video.speed_preset;
    enc_cfg.rate_control = run.config.video.rate_control.mode;
    enc_cfg.quality_preset = run.config.video.rate_control.quality_preset;
    enc_cfg.quality = run.config.video.rate_control.quality;
    enc_cfg.keyframe_interval = run.config.video.keyframe_interval;
    enc_cfg.max_b_frames = run.config.video.max_b_frames;
    enc_cfg.closed_gop = force_closed_gop ? true : run.config.video.closed_gop;
    enc_cfg.preserve_alpha = run.config.video.preserve_alpha ||
                             run.config.video.profile == hal::VideoProfile::prores_4444 ||
                             run.config.video.profile == hal::VideoProfile::prores_4444_xq;

    core::Status enc_status;
    out_encoder = create_configured_video_encoder(run.runtime->backends, run.config.video, enc_cfg,
                                                  enc_status);
    if (!out_encoder || !enc_status.ok()) {
      return enc_status.ok() ? core::Status(core::ErrorCode::unsupported_format) : enc_status;
    }
    active_backend = std::string(out_encoder->backend_name());
    return {};
  }

  core::Status setup_audio_encoder(const RunContext& run, hal::AudioStreamParams& out_params,
                                   detail::ResolvedAudioFormat& out_format,
                                   std::string& active_backend,
                                   std::unique_ptr<hal::IAudioEncoder>& out_encoder) const {
    const core::AudioFormat afmt = run.graph->audio()->format();
    const core::Expected<detail::ResolvedAudioFormat> resolved =
        detail::resolve_audio_output_format(run.config.audio, afmt);
    if (!resolved) {
      return resolved.error();
    }
    out_format = resolved.value();

    hal::AudioEncoderConfig a_cfg;
    a_cfg.codec = detail::to_hal_audio_codec(run.config.audio.codec);
    a_cfg.sample_rate = out_format.sample_rate;
    a_cfg.channel_count = out_format.layout.channels;
    a_cfg.channel_layout = out_format.layout;
    a_cfg.bitrate = run.config.audio.bitrate_bps;

    core::Status a_status{};
    out_encoder = detail::create_export_audio_encoder(run.runtime->backends, run.config.audio,
                                                      a_cfg, a_status);
    if (!out_encoder || !a_status.ok()) {
      return a_status.ok() ? core::Status(core::ErrorCode::audio_encode_config_unsupported)
                           : a_status;
    }
    active_backend = std::string(out_encoder->backend_name());
    core::Expected<hal::AudioStreamParams> params = out_encoder->stream_params();
    if (!params) {
      return params.error();
    }
    out_params = params.value();
    return {};
  }

  core::Status open_video_segment_muxer(const RunContext& run,
                                        const hal::IVideoEncoder& video_encoder,
                                        const std::filesystem::path& seg_path,
                                        ffmpeg::Muxer& muxer) const {
    std::vector<hal::StreamParams> streams;
    hal::StreamParams vp;
    vp.kind = hal::StreamKind::video;
    vp.video = video_encoder.stream_params();
    streams.push_back(std::move(vp));

    std::string mux_format = run.config.container.format;
    if (mux_format == "mkv") {
      mux_format = "matroska";
    }
    hal::MuxOptions mux_opts;
    mux_opts.interleave = true;
    // 临时分段关闭 fast_start，避免重复写盘；最终合并输出再按配置启用 fast_start。
    mux_opts.fast_start = false;
    if (const core::Status opened =
            muxer.open(core::path_to_utf8(seg_path), mux_format, streams, mux_opts);
        !opened.ok()) {
      return opened;
    }
    return muxer.write_header();
  }

  core::Status open_export_muxer(const RunContext& run, const hal::IVideoEncoder* video_encoder,
                                 const hal::AudioStreamParams& audio_stream_params,
                                 const detail::PreparedSubtitleExport& subtitle_export,
                                 ffmpeg::Muxer& muxer, std::uint8_t& video_stream_idx,
                                 std::uint8_t& audio_stream_idx,
                                 std::vector<std::uint8_t>& subtitle_stream_indices) const {
    std::vector<hal::StreamParams> streams;
    if (run.has_video) {
      video_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams vp;
      vp.kind = hal::StreamKind::video;
      vp.video = video_encoder->stream_params();
      streams.push_back(vp);
    }
    if (run.has_audio) {
      audio_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams ap;
      ap.kind = hal::StreamKind::audio;
      ap.audio = audio_stream_params;
      streams.push_back(ap);
    }
    subtitle_stream_indices.clear();
    if (subtitle_export.soft_mux_enabled) {
      subtitle_stream_indices.reserve(subtitle_export.soft_streams.size());
      for (const hal::SubtitleStreamParams& sp_params : subtitle_export.soft_streams) {
        subtitle_stream_indices.push_back(static_cast<std::uint8_t>(streams.size()));
        hal::StreamParams sp;
        sp.kind = hal::StreamKind::subtitle;
        sp.subtitle = sp_params;
        streams.push_back(std::move(sp));
      }
    }
    if (streams.empty()) {
      return core::ErrorCode::invalid_argument;
    }

    std::string mux_format = run.config.container.format;
    if (mux_format == "mkv") {
      mux_format = "matroska";
    }
    const bool is_mp4_family =
        (mux_format == "mp4" || mux_format == "mov" || mux_format == "m4a");
    hal::MuxOptions mux_opts;
    mux_opts.interleave = true;
    mux_opts.fast_start = run.config.container.fast_start && is_mp4_family;
    mux_opts.metadata = run.config.container.metadata;
    if (const core::Status opened =
            muxer.open(core::path_to_utf8(run.staged_path), mux_format, streams, mux_opts);
        !opened.ok()) {
      return opened;
    }
    return muxer.write_header();
  }

  core::Status run_video_export_phase(
      const RunContext& run, hal::IVideoEncoder& video_encoder, ffmpeg::Muxer& muxer,
      std::mutex& mux_mutex, std::uint32_t target_w, std::uint32_t target_h,
      std::uint8_t video_stream_idx, core::RationalFps export_fps,
      std::uint64_t start_frame_index, std::uint64_t total_frames,
      std::uint64_t& committed_video_frames, bool& out_paused,
      const std::function<core::Status(std::chrono::nanoseconds)>& pump_audio_interleaved) {
    out_paused = false;
    // 编码前重采样缓冲池、GPU YUV（NV12 / 10-bit P010）直出回读缓冲池与 CFR 空隙帧池。
    const bool preserve_alpha = run.config.video.preserve_alpha ||
                                run.config.video.profile == hal::VideoProfile::prores_4444 ||
                                run.config.video.profile == hal::VideoProfile::prores_4444_xq;
    struct TransparentCanvasGuard {
      EditorRuntime* rt = nullptr;
      ~TransparentCanvasGuard() {
        if (rt != nullptr) {
          rt->clear_transparent_canvas.store(false, std::memory_order_release);
        }
      }
    } transparent_guard{run.runtime.get()};
    run.runtime->clear_transparent_canvas.store(preserve_alpha, std::memory_order_release);

    hal::ColorInfo export_color = run.config.video.color;
    if (preserve_alpha) {
      export_color.alpha = hal::AlphaMode::straight;
    }
    std::shared_ptr<const core::BakedColorLut3D> output_color_lut;
    if (run.runtime->color_backend != nullptr) {
      output_color_lut = run.runtime->color_backend->bake_output_lut(
          run.runtime->working_primaries, export_color);
    }

    const bool prefer_10bit_yuv =
        (run.config.video.color.bit_depth == hal::BitDepth::bit10 ||
         run.config.video.codec == hal::VideoCodec::prores ||
         run.config.video.profile == hal::VideoProfile::hevc_main10);
    const hal::PixelFormat yuv_readback_fmt =
        prefer_10bit_yuv ? hal::PixelFormat::p010 : hal::PixelFormat::nv12;
    const hal::PixelFormat platform_export_fmt =
        (run.config.video.codec == hal::VideoCodec::prores)
            ? hal::PixelFormat::p210
            : (prefer_10bit_yuv ? hal::PixelFormat::p010 : hal::PixelFormat::nv12);
    struct RenderResGuard {
      VideoPipeline* pipe = nullptr;
      ~RenderResGuard() {
        if (pipe != nullptr) {
          pipe->set_render_resolution_override(0U, 0U);
        }
      }
    } render_res_guard{};

    // 当导出尺寸与草稿 canvas 同宽高比且更小（如 4K 草稿导出 1080p）时，
    // 直接将管线有效渲染分辨率降至目标尺寸：上游 4K 素材自动降采样省 4× 算力，
    // 且保持 same_size == true 直通 GPU 零拷贝硬件编码。
    std::uint32_t effective_render_w = run.content.canvas_width;
    std::uint32_t effective_render_h = run.content.canvas_height;
    if (target_w >= 2U && target_h >= 2U && run.content.canvas_width >= 2U &&
        run.content.canvas_height >= 2U && target_w <= run.content.canvas_width &&
        target_h <= run.content.canvas_height &&
        (target_w < run.content.canvas_width || target_h < run.content.canvas_height)) {
      const double canvas_ar = static_cast<double>(run.content.canvas_width) /
                               static_cast<double>(run.content.canvas_height);
      const double target_ar = static_cast<double>(target_w) / static_cast<double>(target_h);
      if (std::abs(canvas_ar - target_ar) / canvas_ar <= 0.01) {
        effective_render_w = target_w;
        effective_render_h = target_h;
        render_res_guard.pipe = &run.graph->video();
        run.graph->video().set_render_resolution_override(target_w, target_h);
      }
    }

    core::FrameBufferPool resample_pool(
        detail::cpu_texture_traits(target_w, target_h, hal::PixelFormat::bgra8, false), 2);
    core::FrameBufferPool yuv_pool(
        detail::cpu_texture_traits(target_w, target_h, yuv_readback_fmt, false), 2);
    core::FrameBufferPool black_pool(
        detail::cpu_texture_traits(effective_render_w, effective_render_h, hal::PixelFormat::bgra8,
                                   /*fill_black=*/!preserve_alpha),
        2);

    std::unique_ptr<SubtitleOverlayRenderer> burn_in_subtitles;
    if (run.config.subtitle.mode == SubtitleExportMode::burn_in &&
        run.content.has_subtitle_tracks()) {
      burn_in_subtitles = std::make_unique<SubtitleOverlayRenderer>(*run.runtime);
    }

    const hal::ExportVideoTimeBase video_tb =
        hal::compute_export_video_time_base(export_fps.num, export_fps.den);
    detail::VideoCommitter video_committer(detail::VideoCommitterConfig{
        cancel_requested_,
        run.graph->renderer().context(),
        video_encoder,
        muxer,
        mux_mutex,
        resample_pool,
        yuv_pool,
        yuv_readback_fmt,
        platform_export_fmt,
        export_color,
        output_color_lut,
        preserve_alpha,
        target_w,
        target_h,
        run.config.video.fill_mode,
        video_stream_idx,
        run.export_in,
        run.export_duration,
        video_tb,
        committed_video_frames,
        [this](std::uint64_t done_frames, std::chrono::nanoseconds pts, double progress,
               bool has_progress) {
          ExportSnapshot snap = snapshot();
          snap.committed_frames = done_frames;
          snap.exported_pts = pts;
          if (has_progress) {
            snap.progress = progress;
          }
          notify_progress(snap);
        },
        burn_in_subtitles.get(),
        run.config.subtitle.track_ids,
    });

    auto transparent_factory = [&black_pool]() -> core::FrameRef {
      core::BufferHandle handle = black_pool.acquire();
      return handle.valid() ? core::FrameRef(std::move(handle)) : core::FrameRef{};
    };

    if (const core::Status attached =
            run.graph->video().attach_export_sink(video_committer, transparent_factory);
        !attached.ok()) {
      return attached;
    }
    // 声明在 video_committer / black_pool / resample_pool 之后：无论正常离开或提前返回，
    // 均严格先 detach_sink() 再析构局部 committer 与缓冲池。
    VideoSinkDetachGuard video_sink_guard{run.graph.get()};

    // 空槽全速背压驱动：4 槽并发流水解码/合成，ExportSink 按 TokenId 保序送编码器。
    core::TokenAdmission admission(kExportAdmissionCapacity);
    auto signal = std::make_shared<ExportTokenSignal>();

    core::Status run_error{};
    const std::uint64_t remaining_frames =
        (start_frame_index < total_frames) ? (total_frames - start_frame_index) : 0U;
    std::uint64_t seg_issued = 0;
    while (seg_issued < remaining_frames) {
      if (cancel_requested_.load(std::memory_order_acquire)) {
        run_error = core::ErrorCode::cancelled;
        break;
      }
      if (pause_requested_.load(std::memory_order_acquire)) {
        out_paused = true;
        break;
      }
      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (signal->failed) {
          run_error = signal->failure_status;
          break;
        }
      }

      // 协同步进音频，使音频交错水位始终领先视频 <= 200ms，防封装缓冲暴涨。
      const auto cur_vpts = std::max(run.export_in, snapshot().exported_pts);
      if (const core::Status a_st =
              pump_audio_interleaved(std::min(run.export_out, cur_vpts + kAudioInterleaveLead));
          !a_st.ok()) {
        if (a_st.error() == core::ErrorCode::cancelled &&
            pause_requested_.load(std::memory_order_acquire) &&
            !cancel_requested_.load(std::memory_order_acquire)) {
          out_paused = true;
          break;
        }
        run_error = a_st;
        break;
      }

      core::VideoToken token;
      // token.context.id 在分段内从 0 递增：既满足 ExportSink 的 0 起连续序号约束，
      // 又让 VideoCommitter 直接生成分段局部 0 起 PTS（最终 Remux 再精确累加全局帧偏移）。
      token.context.id = seg_issued;
      token.context.epoch = run.run_epoch;
      token.context.speed = 1.0;
      token.context.output_kind = core::OutputKind::export_;
      token.context.cancel = epochs_.view();
      token.context.clock = nullptr;
      token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
      token.timeline_ts = run.export_in + export_fps.timestamp(start_frame_index + seg_issued);

      core::Expected<core::TokenAdmission::Slot> acquired = admission.try_acquire(token);
      if (!acquired) {
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->cv.wait_for(lock, std::chrono::milliseconds(5), [&] {
          return admission.available() > 0 || signal->failed ||
                 cancel_requested_.load(std::memory_order_acquire) ||
                 pause_requested_.load(std::memory_order_acquire);
        });
        continue;
      }
      ++seg_issued;

      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        ++signal->in_flight;
      }
      core::dispatch_on(
          run.runtime->token,
          run_export_video_token(run.graph, signal, token, std::move(acquired).value()));
    }

    // 等待全部在途视频 Token 彻底排空（暂停路径不强行 abort，让已入槽 <= 4 帧完整落盘保序封口）。
    if (!run_error.ok()) {
      epochs_.advance();
      run.graph->abort_in_flight(/*permanent=*/false);
    }
    {
      std::unique_lock<std::mutex> lock(signal->mutex);
      signal->cv.wait(lock, [&] { return signal->in_flight == 0; });
      if (cancel_requested_.load(std::memory_order_acquire)) {
        run_error = core::ErrorCode::cancelled;
        out_paused = false;
      } else if (run_error.ok() && signal->failed) {
        run_error = signal->failure_status;
        out_paused = false;
      }
    }
    return run_error;
  }

  detail::WavExportResult run_muxed_export(const RunContext& run,
                                           std::unique_ptr<hal::IVideoEncoder> video_encoder,
                                           std::uint32_t target_w, std::uint32_t target_h,
                                           std::string active_video_backend,
                                           const detail::PreparedSubtitleExport& subtitle_export) {
    const core::RationalFps export_fps = run.config.video.fps.value_or(run.runtime->fps);
    const std::uint64_t total_frames =
        run.has_video ? compute_total_video_frames(export_fps, run.export_duration) : 0U;
    const std::int64_t start_audio_sample =
        (run.has_audio && run.graph->audio() != nullptr)
            ? core::time_to_sample(run.export_in, run.graph->audio()->format().sample_rate)
            : 0;

    // 2b. 配置音频编码器（当启用音频且草稿存在有效音轨时），必要时执行 Pass 1 响度计量。
    std::unique_ptr<hal::IAudioEncoder> audio_encoder;
    hal::AudioStreamParams audio_stream_params{};
    detail::ResolvedAudioFormat audio_out_fmt{};
    std::string active_audio_backend;
    detail::LoudnessNormalizationPlan norm_plan{};
    std::optional<double> active_measured_lufs =
        run.resume_checkpoint.has_value() ? run.resume_checkpoint->measured_lufs : std::nullopt;
    if (run.has_audio) {
      if (const core::Status st = setup_audio_encoder(run, audio_stream_params, audio_out_fmt,
                                                      active_audio_backend, audio_encoder);
          !st.ok()) {
        return detail::WavExportResult{ExportState::failed, st, 0};
      }
      if (run.config.audio.target_lufs.has_value()) {
        if (active_measured_lufs.has_value()) {
          norm_plan = detail::build_loudness_plan_from_measured(
              *active_measured_lufs, *run.config.audio.target_lufs,
              run.config.audio.true_peak_limit_dbtp);
        } else {
          core::Expected<detail::LoudnessNormalizationPlan> measured =
              detail::measure_export_loudness(*run.graph, run.config.audio, audio_out_fmt,
                                              run.export_in, run.export_out, run.run_epoch,
                                              epochs_.view(), stop_requested_);
          if (!measured) {
            if (measured.error() == core::ErrorCode::cancelled &&
                pause_requested_.load(std::memory_order_acquire) &&
                !cancel_requested_.load(std::memory_order_acquire)) {
              const std::filesystem::path staging_dir = core::utf8_to_path(
                  detail::make_resume_staging_dir(run.config.output_path));
              std::error_code ec;
              std::filesystem::create_directories(staging_dir, ec);
              ExportCheckpoint cp = build_checkpoint(
                  run, target_w, target_h, export_fps, /*next_video_frame_index=*/0U, total_frames,
                  start_audio_sample, /*audio_pcm_frames=*/0U, std::nullopt, staging_dir, {}, {},
                  staging_dir / "audio.pcm");
              {
                std::lock_guard<std::mutex> lock(mutex_);
                paused_checkpoint_ = std::move(cp);
              }
              return detail::WavExportResult{ExportState::paused, {}, 0};
            }
            const ExportState st =
                (measured.error() == core::ErrorCode::cancelled ||
                 cancel_requested_.load(std::memory_order_acquire))
                    ? ExportState::cancelled
                    : ExportState::failed;
            return detail::WavExportResult{
                st, st == ExportState::cancelled ? core::ErrorCode::cancelled : measured.error(),
                0};
          }
          norm_plan = measured.value();
          active_measured_lufs = norm_plan.measured_lufs;
        }
      }
    }

    // 3. 装配封装器并打开同目录 .part 临时文件（staged_guard 声明在 muxer 之前，保证先关句柄再删文件）。
    detail::StagedFileGuard staged_guard(run.staged_path);
    ffmpeg::Muxer muxer;
    std::uint8_t video_stream_idx = 0;
    std::uint8_t audio_stream_idx = 0;
    std::vector<std::uint8_t> subtitle_stream_indices;
    if (const core::Status opened = open_export_muxer(
            run, video_encoder.get(), audio_stream_params, subtitle_export, muxer,
            video_stream_idx, audio_stream_idx, subtitle_stream_indices);
        !opened.ok()) {
      return detail::WavExportResult{ExportState::failed, opened, 0};
    }
    if (const core::Status sub_st = detail::emit_soft_subtitle_packets(
            subtitle_export, subtitle_stream_indices, muxer);
        !sub_st.ok()) {
      return detail::WavExportResult{ExportState::failed, sub_st, 0};
    }

    // 4. 经 EpochBarrier 复位复用的解码器与 Reader 到 export_in，不重建硬解会话。
    if (const core::Status synced = run.graph->barrier().run(run.run_epoch, run.export_in);
        !synced.ok()) {
      return detail::WavExportResult{ExportState::failed, synced, 0};
    }

    // 5. 上报初始后端快照，并挂载音频提交器。
    std::mutex mux_mutex;
    std::uint64_t committed_video_frames = 0;
    {
      ExportSnapshot init_snap = snapshot();
      init_snap.total_frames = total_frames;
      init_snap.active_video_backend = std::move(active_video_backend);
      init_snap.active_audio_backend = std::move(active_audio_backend);
      notify_progress(init_snap);
    }

    std::unique_ptr<detail::AudioCommitter> audio_committer;
    detail::AudioSinkDetachGuard audio_sink_guard(run.graph.get(), false);
    std::int64_t audio_next_sample = start_audio_sample;
    std::int64_t audio_end_sample = 0;
    if (run.has_audio) {
      const core::AudioFormat afmt = run.graph->audio()->format();
      audio_committer = std::make_unique<detail::AudioCommitter>(
          *audio_encoder, muxer, mux_mutex, audio_stream_idx, audio_out_fmt.layout.channels);
      if (const core::Status conv_ok = audio_committer->configure_converter(
              afmt, audio_out_fmt.sample_rate, audio_out_fmt.layout);
          !conv_ok.ok()) {
        return detail::WavExportResult{ExportState::failed, conv_ok, 0};
      }
      audio_committer->configure_normalization(norm_plan, audio_out_fmt.sample_rate);
      if (const core::Status attached =
              run.graph->audio()->attach_offline_sink(*audio_committer);
          !attached.ok()) {
        return detail::WavExportResult{ExportState::failed, attached, 0};
      }
      audio_sink_guard.arm();
      audio_end_sample = core::time_to_sample(run.export_out, afmt.sample_rate);
    }

    auto pump_audio_until = [&](std::chrono::nanoseconds target_ts,
                                bool flush_tail) -> core::Status {
      if (!run.has_audio) {
        return {};
      }
      const core::AudioFormat afmt = run.graph->audio()->format();
      const std::int64_t target_sample =
          flush_tail ? audio_end_sample
                     : std::min(audio_end_sample, core::time_to_sample(target_ts, afmt.sample_rate));
      // 尾部排空阶段（视频已全部提交）仅响应显式 cancel_requested_，避免末帧收尾瞬间遇暂停误判取消。
      const std::atomic<bool>& stop_flag = flush_tail ? cancel_requested_ : stop_requested_;
      return detail::pump_audio_range(*run.graph->audio(), audio_next_sample, target_sample,
                                      run.run_epoch, epochs_.view(), stop_flag, flush_tail);
    };

    // 6. 音视频主编码循环（正常单段路径零额外拷贝/零 Remux）。
    core::Status run_error{};
    bool paused = false;
    if (run.has_video) {
      run_error = run_video_export_phase(
          run, *video_encoder, muxer, mux_mutex, target_w, target_h, video_stream_idx,
          export_fps, /*start_frame_index=*/0U, total_frames, committed_video_frames, paused,
          [&](std::chrono::nanoseconds target_ts) {
            return pump_audio_until(target_ts, /*flush_tail=*/false);
          });
    } else if (run.has_audio) {
      const core::AudioFormat afmt = run.graph->audio()->format();
      detail::AudioPumpProgress prog{
          afmt.sample_rate, run.export_in, run.export_out,
          [this](std::chrono::nanoseconds pts, double progress, bool has_progress) {
            report_audio_progress(pts, progress, has_progress);
          }};
      run_error = detail::pump_audio_range(*run.graph->audio(), audio_next_sample, audio_end_sample,
                                           run.run_epoch, epochs_.view(), stop_requested_,
                                           /*flush_tail=*/true, &prog);
      if (run_error.error() == core::ErrorCode::cancelled &&
          pause_requested_.load(std::memory_order_acquire) &&
          !cancel_requested_.load(std::memory_order_acquire)) {
        paused = true;
        run_error = {};
      }
    }

    // 6b. 后台暂停封口路径：将已完成视频帧封口至 staging_dir/seg_000 并返回 ExportCheckpoint。
    if (paused && run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      if (run.has_video && committed_video_frames > 0U) {
        run_error = video_encoder->flush();
        if (run_error.ok()) {
          run_error = detail::drain_encoder_to_muxer(
              [&] { return core::sync_wait(video_encoder->retrieve_packet()); }, muxer,
              video_stream_idx, /*stop_on_eof=*/true);
        }
      }
      audio_sink_guard.detach();
      run.graph->video().detach_sink();
      if (run_error.ok() && run.has_video && committed_video_frames > 0U) {
        run_error = muxer.write_trailer();
      }
      muxer.close();
      video_encoder.reset();
      audio_encoder.reset();

      if (run_error.ok()) {
        const std::filesystem::path staging_dir = core::utf8_to_path(
            run.resume_checkpoint.has_value()
                ? run.resume_checkpoint->staging_dir
                : detail::make_resume_staging_dir(run.config.output_path));
        std::error_code ec;
        std::filesystem::create_directories(staging_dir, ec);
        if (ec) {
          staged_guard.cleanup();
          return detail::WavExportResult{ExportState::failed,
                                         core::ErrorCode::container_write_failed, 0};
        }

        std::vector<std::string> seg_paths;
        std::vector<std::uint64_t> seg_counts;
        if (run.has_video && committed_video_frames > 0U) {
          const std::filesystem::path seg0 =
              make_segment_path(staging_dir, 0U, run.config.container.format);
          const core::Status moved = atomic_replace_file(run.staged_path, seg0);
          if (!moved.ok()) {
            staged_guard.cleanup();
            return detail::WavExportResult{ExportState::failed, moved, 0};
          }
          staged_guard.disarm();
          seg_paths.push_back(core::path_to_utf8(seg0));
          seg_counts.push_back(committed_video_frames);
        } else {
          staged_guard.cleanup();
        }

        const std::filesystem::path pcm_path =
            run.has_audio ? (staging_dir / "audio.pcm") : std::filesystem::path{};
        ExportCheckpoint cp = build_checkpoint(
            run, target_w, target_h, export_fps, committed_video_frames, total_frames,
            start_audio_sample, /*audio_pcm_frames=*/0U, active_measured_lufs, staging_dir,
            std::move(seg_paths), std::move(seg_counts), pcm_path);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          paused_checkpoint_ = std::move(cp);
        }
        return detail::WavExportResult{ExportState::paused, {}, 0};
      }
      staged_guard.cleanup();
      return detail::WavExportResult{ExportState::failed, run_error, 0};
    }

    // 7. 尾部排空：补齐剩余音频 -> 响度限幅尾帧排空 -> 视频/音频编码器 flush -> write_trailer -> close -> 原子重命名。
    if (run_error.ok() && run.has_audio) {
      run_error = pump_audio_until(run.export_out, /*flush_tail=*/true);
      if (run_error.ok() && audio_committer != nullptr) {
        core::TokenContext flush_ctx{};
        flush_ctx.epoch = run.run_epoch;
        flush_ctx.output_kind = core::OutputKind::export_;
        run_error = audio_committer->flush(flush_ctx);
      }
    }
    if (run_error.ok() && run.has_video) {
      run_error = video_encoder->flush();
      if (run_error.ok()) {
        run_error = detail::drain_encoder_to_muxer(
            [&] { return core::sync_wait(video_encoder->retrieve_packet()); }, muxer,
            video_stream_idx, /*stop_on_eof=*/true);
      }
    }
    if (run_error.ok() && run.has_audio) {
      run_error = audio_encoder->flush();
      if (run_error.ok()) {
        run_error = detail::drain_encoder_to_muxer([&] { return audio_encoder->next_packet(); },
                                                   muxer, audio_stream_idx, /*stop_on_eof=*/true);
      }
    }

    // 卸下导出 Sink（保留底层热解码器与 Reader），销毁编码器前先完成封装收尾。
    audio_sink_guard.detach();
    run.graph->video().detach_sink();

    if (run_error.ok()) {
      run_error = muxer.write_trailer();
    }
    // 严格先 close 释放文件句柄再重命名/清理，防止 Windows ERROR_SHARING_VIOLATION。
    muxer.close();
    video_encoder.reset();
    audio_encoder.reset();

    if (run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      const core::Status replaced = atomic_replace_file(run.staged_path, run.output_path);
      if (replaced.ok()) {
        staged_guard.disarm();
        if (run.resume_checkpoint.has_value()) {
          detail::discard_checkpoint_files(*run.resume_checkpoint);
        }
        std::error_code ec;
        const std::uint64_t final_bytes =
            static_cast<std::uint64_t>(std::filesystem::file_size(run.output_path, ec));
        return detail::WavExportResult{ExportState::completed, {}, final_bytes};
      }
      run_error = replaced;
    }

    // 取消或失败回滚：彻底删除 .part 临时文件，绝不污染原目标路径。
    staged_guard.cleanup();
    if (cancel_requested_.load(std::memory_order_acquire) && run.resume_checkpoint.has_value()) {
      detail::discard_checkpoint_files(*run.resume_checkpoint);
    }
    const ExportState final_state =
        (run_error.error() == core::ErrorCode::cancelled ||
         cancel_requested_.load(std::memory_order_acquire))
            ? ExportState::cancelled
            : ExportState::failed;
    return detail::WavExportResult{
        final_state, final_state == ExportState::cancelled ? core::ErrorCode::cancelled : run_error,
        0};
  }

  detail::WavExportResult run_resumed_segmented_export(
      const RunContext& run, std::unique_ptr<hal::IVideoEncoder> video_encoder,
      std::uint32_t target_w, std::uint32_t target_h, std::string active_video_backend,
      const detail::PreparedSubtitleExport& subtitle_export) {
    if (!run.resume_checkpoint.has_value()) {
      return detail::WavExportResult{ExportState::failed, core::ErrorCode::invalid_argument, 0};
    }
    const ExportCheckpoint& cp = *run.resume_checkpoint;
    const core::RationalFps export_fps = run.config.video.fps.value_or(run.runtime->fps);
    const std::uint64_t total_frames =
        run.has_video ? compute_total_video_frames(export_fps, run.export_duration) : 0U;
    const std::uint64_t start_frame_index = cp.next_video_frame_index;
    const bool need_video_encode = run.has_video && (start_frame_index < total_frames);

    const std::filesystem::path staging_dir = core::utf8_to_path(cp.staging_dir);
    {
      std::error_code ec;
      std::filesystem::create_directories(staging_dir, ec);
      if (ec) {
        return detail::WavExportResult{ExportState::failed,
                                       core::ErrorCode::container_write_failed, 0};
      }
    }

    // 1. 音频管线：复用 Pass 1 响度缓存（跳过 Pass 1），以无损管线原生 f32 PCM 追加写盘。
    detail::ResolvedAudioFormat audio_out_fmt{};
    detail::LoudnessNormalizationPlan norm_plan{};
    std::optional<double> active_measured_lufs = cp.measured_lufs;
    core::AudioFormat audio_src_fmt{};
    std::int64_t audio_next_sample = cp.next_audio_sample;
    std::int64_t audio_end_sample = 0;
    std::uint64_t audio_pcm_frames = cp.audio_pcm_frames;
    const std::filesystem::path audio_pcm_path =
        run.has_audio ? (cp.audio_pcm_path.empty() ? (staging_dir / "audio.pcm")
                                                   : core::utf8_to_path(cp.audio_pcm_path))
                      : std::filesystem::path{};

    if (run.has_audio) {
      audio_src_fmt = run.graph->audio()->format();
      const auto resolved = detail::resolve_audio_output_format(run.config.audio, audio_src_fmt);
      if (!resolved) {
        return detail::WavExportResult{ExportState::failed, resolved.error(), 0};
      }
      audio_out_fmt = resolved.value();
      audio_end_sample = core::time_to_sample(run.export_out, audio_src_fmt.sample_rate);

      if (run.config.audio.target_lufs.has_value()) {
        if (active_measured_lufs.has_value()) {
          norm_plan = detail::build_loudness_plan_from_measured(
              *active_measured_lufs, *run.config.audio.target_lufs,
              run.config.audio.true_peak_limit_dbtp);
        } else {
          core::Expected<detail::LoudnessNormalizationPlan> measured =
              detail::measure_export_loudness(*run.graph, run.config.audio, audio_out_fmt,
                                              run.export_in, run.export_out, run.run_epoch,
                                              epochs_.view(), stop_requested_);
          if (!measured) {
            if (measured.error() == core::ErrorCode::cancelled &&
                pause_requested_.load(std::memory_order_acquire) &&
                !cancel_requested_.load(std::memory_order_acquire)) {
              ExportCheckpoint updated = build_checkpoint(
                  run, target_w, target_h, export_fps, start_frame_index, total_frames,
                  audio_next_sample, audio_pcm_frames, std::nullopt, staging_dir,
                  cp.segment_paths, cp.segment_frame_counts, audio_pcm_path);
              {
                std::lock_guard<std::mutex> lock(mutex_);
                paused_checkpoint_ = std::move(updated);
              }
              return detail::WavExportResult{ExportState::paused, {}, 0};
            }
            const ExportState st =
                (measured.error() == core::ErrorCode::cancelled ||
                 cancel_requested_.load(std::memory_order_acquire))
                    ? ExportState::cancelled
                    : ExportState::failed;
            if (st == ExportState::cancelled) {
              detail::discard_checkpoint_files(cp);
            }
            return detail::WavExportResult{
                st, st == ExportState::cancelled ? core::ErrorCode::cancelled : measured.error(),
                0};
          }
          norm_plan = measured.value();
          active_measured_lufs = norm_plan.measured_lufs;
        }
      }
    }

    // 2. 打开当前视频分段封装器（仅含视频流；音频写无损 PCM 暂存文件）。
    std::vector<std::string> seg_paths = cp.segment_paths;
    std::vector<std::uint64_t> seg_counts = cp.segment_frame_counts;
    const std::filesystem::path cur_seg_path =
        need_video_encode
            ? make_segment_path(staging_dir, seg_paths.size(), run.config.container.format)
            : std::filesystem::path{};
    detail::StagedFileGuard seg_guard(cur_seg_path);
    ffmpeg::Muxer seg_muxer;
    if (need_video_encode) {
      if (const core::Status opened =
              open_video_segment_muxer(run, *video_encoder, cur_seg_path, seg_muxer);
          !opened.ok()) {
        return detail::WavExportResult{ExportState::failed, opened, 0};
      }
    } else {
      seg_guard.disarm();
    }

    // 3. 打开/追加无损 PCM 音频文件并挂载 PcmStagingCommitter。
    std::fstream pcm_file;
    std::unique_ptr<PcmStagingCommitter> pcm_committer;
    detail::AudioSinkDetachGuard audio_sink_guard(run.graph.get(), false);
    if (run.has_audio) {
      if (audio_pcm_frames == 0U) {
        pcm_file.open(audio_pcm_path,
                      std::ios::binary | std::ios::out | std::ios::trunc);
      } else {
        const std::uint64_t expected_bytes =
            audio_pcm_frames * static_cast<std::uint64_t>(audio_src_fmt.channel_count) *
            sizeof(float);
        std::error_code ec;
        std::filesystem::resize_file(audio_pcm_path, expected_bytes, ec);
        if (ec) {
          seg_muxer.close();
          return detail::WavExportResult{ExportState::failed,
                                         core::ErrorCode::container_write_failed, 0};
        }
        pcm_file.open(audio_pcm_path,
                      std::ios::binary | std::ios::in | std::ios::out);
        if (pcm_file) {
          pcm_file.seekp(static_cast<std::streamoff>(expected_bytes), std::ios::beg);
        }
      }
      if (!pcm_file) {
        seg_muxer.close();
        return detail::WavExportResult{ExportState::failed,
                                       core::ErrorCode::container_open_failed, 0};
      }
      pcm_committer = std::make_unique<PcmStagingCommitter>(pcm_file, audio_src_fmt.channel_count,
                                                            audio_pcm_frames);
      if (const core::Status attached =
              run.graph->audio()->attach_offline_sink(*pcm_committer);
          !attached.ok()) {
        pcm_file.close();
        seg_muxer.close();
        return detail::WavExportResult{ExportState::failed, attached, 0};
      }
      audio_sink_guard.arm();
    }

    // 4. 经 EpochBarrier 复位解码器与 Reader 至当前续导视频时刻（AudioPipeline 按 SampleRange 自动精确定位）。
    const std::chrono::nanoseconds barrier_ts =
        need_video_encode ? (run.export_in + export_fps.timestamp(start_frame_index))
                          : run.export_in;
    if (const core::Status synced = run.graph->barrier().run(run.run_epoch, barrier_ts);
        !synced.ok()) {
      audio_sink_guard.detach();
      pcm_file.close();
      seg_muxer.close();
      return detail::WavExportResult{ExportState::failed, synced, 0};
    }

    {
      ExportSnapshot init_snap = snapshot();
      init_snap.total_frames = total_frames;
      init_snap.committed_frames = start_frame_index;
      if (!active_video_backend.empty()) {
        init_snap.active_video_backend = std::move(active_video_backend);
      }
      notify_progress(init_snap);
    }

    auto pump_audio_until = [&](std::chrono::nanoseconds target_ts,
                                bool flush_tail) -> core::Status {
      if (!run.has_audio) {
        return {};
      }
      const std::int64_t target_sample =
          flush_tail
              ? audio_end_sample
              : std::min(audio_end_sample, core::time_to_sample(target_ts, audio_src_fmt.sample_rate));
      return detail::pump_audio_range(*run.graph->audio(), audio_next_sample, target_sample,
                                      run.run_epoch, epochs_.view(), stop_requested_, flush_tail);
    };

    // 5. 续导音视频主循环。
    std::mutex mux_mutex;
    std::uint64_t committed_video_frames = start_frame_index;
    core::Status run_error{};
    bool paused = false;

    if (need_video_encode) {
      run_error = run_video_export_phase(
          run, *video_encoder, seg_muxer, mux_mutex, target_w, target_h, /*video_stream_idx=*/0U,
          export_fps, start_frame_index, total_frames, committed_video_frames, paused,
          [&](std::chrono::nanoseconds target_ts) {
            return pump_audio_until(target_ts, /*flush_tail=*/false);
          });
    } else if (!run.has_video && run.has_audio) {
      detail::AudioPumpProgress prog{
          audio_src_fmt.sample_rate, run.export_in, run.export_out,
          [this](std::chrono::nanoseconds pts, double progress, bool has_progress) {
            report_audio_progress(pts, progress, has_progress);
          }};
      run_error = detail::pump_audio_range(*run.graph->audio(), audio_next_sample, audio_end_sample,
                                           run.run_epoch, epochs_.view(), stop_requested_,
                                           /*flush_tail=*/true, &prog);
      if (run_error.error() == core::ErrorCode::cancelled &&
          pause_requested_.load(std::memory_order_acquire) &&
          !cancel_requested_.load(std::memory_order_acquire)) {
        paused = true;
        run_error = {};
      }
    }

    // 6. 尾部补齐剩余 PCM 音频（未暂停时）。
    if (!paused && run_error.ok() && run.has_audio) {
      const core::Status tail_st = pump_audio_until(run.export_out, /*flush_tail=*/true);
      if (!tail_st.ok()) {
        if (tail_st.error() == core::ErrorCode::cancelled &&
            pause_requested_.load(std::memory_order_acquire) &&
            !cancel_requested_.load(std::memory_order_acquire)) {
          paused = true;
        } else {
          run_error = tail_st;
        }
      }
    }

    // 7. 排空并封口当前视频分段、刷新并关闭 PCM 音频文件、彻底释放编码器与导出 Sink。
    const std::uint64_t seg_committed = committed_video_frames - start_frame_index;
    if (run_error.ok() && need_video_encode && seg_committed > 0U) {
      run_error = video_encoder->flush();
      if (run_error.ok()) {
        run_error = detail::drain_encoder_to_muxer(
            [&] { return core::sync_wait(video_encoder->retrieve_packet()); }, seg_muxer,
            /*stream_idx=*/0U, /*stop_on_eof=*/true);
      }
    }
    if (run_error.ok() && run.has_audio && pcm_committer != nullptr) {
      run_error = pcm_committer->flush_disk();
    }

    audio_sink_guard.detach();
    run.graph->video().detach_sink();
    if (pcm_file.is_open()) {
      pcm_file.close();
    }

    if (run_error.ok() && need_video_encode && seg_committed > 0U) {
      run_error = seg_muxer.write_trailer();
    }
    seg_muxer.close();
    video_encoder.reset();

    if (run_error.ok() && need_video_encode && seg_committed > 0U) {
      seg_guard.disarm();
      seg_paths.push_back(core::path_to_utf8(cur_seg_path));
      seg_counts.push_back(seg_committed);
    } else if (need_video_encode) {
      seg_guard.cleanup();
    }

    // 8. 若再次触发暂停，保存更新后的 ExportCheckpoint 并返回 paused。
    if (paused && run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      ExportCheckpoint updated = build_checkpoint(
          run, target_w, target_h, export_fps, committed_video_frames, total_frames,
          audio_next_sample, audio_pcm_frames, active_measured_lufs, staging_dir,
          std::move(seg_paths), std::move(seg_counts), audio_pcm_path);
      {
        std::lock_guard<std::mutex> lock(mutex_);
        paused_checkpoint_ = std::move(updated);
      }
      return detail::WavExportResult{ExportState::paused, {}, 0};
    }

    // 9. 全部分段与无损 PCM 完成后：执行包级 Remux（或 WAV 最终封口）-> 原子替换 -> 清理 staging_dir。
    if (run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      const std::filesystem::path merged_staged = make_staging_path(run.output_path);
      detail::StagedFileGuard merged_guard(merged_staged);

      if (!run.has_video && run.has_audio && run.config.container.format == "wav") {
        run_error = detail::finalize_wav_from_pcm(
            audio_pcm_path, audio_src_fmt, audio_pcm_frames, run.config.audio, norm_plan,
            merged_staged, cancel_requested_);
      } else {
        std::vector<std::filesystem::path> seg_fs_paths;
        seg_fs_paths.reserve(seg_paths.size());
        for (const std::string& p : seg_paths) {
          seg_fs_paths.push_back(core::utf8_to_path(p));
        }

        const bool preserve_alpha =
            run.config.video.preserve_alpha ||
            run.config.video.profile == hal::VideoProfile::prores_4444 ||
            run.config.video.profile == hal::VideoProfile::prores_4444_xq;
        hal::ColorInfo export_color = run.config.video.color;
        if (preserve_alpha) {
          export_color.alpha = hal::AlphaMode::straight;
        }
        const hal::ExportVideoTimeBase video_tb =
            hal::compute_export_video_time_base(export_fps.num, export_fps.den);

        std::string merged_audio_backend;
        run_error = detail::remux_export_segments(detail::RemuxExportRequest{
            std::move(seg_fs_paths),
            audio_pcm_path,
            audio_src_fmt,
            audio_pcm_frames,
            run.config,
            video_tb,
            target_w,
            target_h,
            export_color,
            preserve_alpha,
            norm_plan,
            subtitle_export,
            run.runtime->backends,
            merged_staged,
            cancel_requested_,
            &merged_audio_backend,
        });
        if (run_error.ok() && !merged_audio_backend.empty()) {
          ExportSnapshot snap = snapshot();
          snap.active_audio_backend = std::move(merged_audio_backend);
          notify_progress(snap);
        }
      }

      if (run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
        const core::Status replaced = atomic_replace_file(merged_staged, run.output_path);
        if (replaced.ok()) {
          merged_guard.disarm();
          ExportCheckpoint cleanup_cp;
          cleanup_cp.output_path = run.config.output_path;
          cleanup_cp.staging_dir = cp.staging_dir;
          cleanup_cp.segment_paths = std::move(seg_paths);
          cleanup_cp.audio_pcm_path =
              audio_pcm_path.empty() ? std::string{} : core::path_to_utf8(audio_pcm_path);
          detail::discard_checkpoint_files(cleanup_cp);

          std::error_code ec;
          const std::uint64_t final_bytes =
              static_cast<std::uint64_t>(std::filesystem::file_size(run.output_path, ec));
          return detail::WavExportResult{ExportState::completed, {}, final_bytes};
        }
        run_error = replaced;
      }
      merged_guard.cleanup();
    }

    if (cancel_requested_.load(std::memory_order_acquire)) {
      ExportCheckpoint cleanup_cp;
      cleanup_cp.output_path = run.config.output_path;
      cleanup_cp.staging_dir = cp.staging_dir;
      cleanup_cp.segment_paths = std::move(seg_paths);
      cleanup_cp.audio_pcm_path =
          audio_pcm_path.empty() ? std::string{} : core::path_to_utf8(audio_pcm_path);
      detail::discard_checkpoint_files(cleanup_cp);
    }

    const ExportState final_state =
        (run_error.error() == core::ErrorCode::cancelled ||
         cancel_requested_.load(std::memory_order_acquire))
            ? ExportState::cancelled
            : ExportState::failed;
    return detail::WavExportResult{
        final_state, final_state == ExportState::cancelled ? core::ErrorCode::cancelled : run_error,
        0};
  }

  void run_export() {
    const RunContext run = capture_run_context();

    // 0. 预检并收集字幕轨（无活跃字幕轨时对既有测试零影响；有字幕轨且 burn_in 时快速返回未实现错误）。
    auto subtitle_prepared =
        detail::prepare_subtitle_export(run.content, run.config, run.export_in, run.export_out);
    if (!subtitle_prepared) {
      finish_with(ExportState::failed, subtitle_prepared.error());
      return;
    }
    const detail::PreparedSubtitleExport& subtitle_export = subtitle_prepared.value();

    const bool use_segmented_resume =
        run.resume_checkpoint.has_value() &&
        (!run.resume_checkpoint->segment_paths.empty() ||
         run.resume_checkpoint->audio_pcm_frames > 0U ||
         run.resume_checkpoint->next_video_frame_index > 0U || !run.has_video);

    // 1. 解析目标输出尺寸并配置视频编码器（如启用视频且尚有未编码帧）。
    std::uint32_t target_w = 0;
    std::uint32_t target_h = 0;
    std::unique_ptr<hal::IVideoEncoder> video_encoder;
    std::string active_video_backend;
    if (run.has_video) {
      const core::RationalFps export_fps = run.config.video.fps.value_or(run.runtime->fps);
      const std::uint64_t total_frames =
          compute_total_video_frames(export_fps, run.export_duration);
      const bool need_video_enc =
          !use_segmented_resume || (run.resume_checkpoint->next_video_frame_index < total_frames);
      if (need_video_enc) {
        if (const core::Status st =
                setup_video_encoder(run, target_w, target_h, active_video_backend, video_encoder,
                                    /*force_closed_gop=*/use_segmented_resume);
            !st.ok()) {
          finish_with(ExportState::failed, st);
          return;
        }
      } else {
        if (!resolve_target_dimensions(run.config.video, run.content.canvas_width,
                                       run.content.canvas_height, target_w, target_h)) {
          finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
          return;
        }
      }
    }

    // 2. 分流：断点续导分段路径 / 纯音频 WAV 单段直写路径 / 通用单段封装路径（零额外拷贝开销）。
    detail::WavExportResult res;
    if (use_segmented_resume) {
      res = run_resumed_segmented_export(run, std::move(video_encoder), target_w, target_h,
                                         std::move(active_video_backend), subtitle_export);
    } else if (!run.has_video && run.has_audio && run.config.container.format == "wav") {
      res = detail::run_wav_export(detail::WavExportContext{
          *run.graph,
          run.config,
          run.output_path,
          run.staged_path,
          run.export_in,
          run.export_out,
          run.run_epoch,
          epochs_.view(),
          stop_requested_,
          [this](std::string_view backend) {
            ExportSnapshot init_snap = snapshot();
            init_snap.active_audio_backend = std::string(backend);
            notify_progress(init_snap);
          },
          [this](std::chrono::nanoseconds pts, double progress, bool has_progress) {
            report_audio_progress(pts, progress, has_progress);
          },
      });
      if (res.state == ExportState::cancelled &&
          pause_requested_.load(std::memory_order_acquire) &&
          !cancel_requested_.load(std::memory_order_acquire)) {
        const std::filesystem::path staging_dir = core::utf8_to_path(
            detail::make_resume_staging_dir(run.config.output_path));
        std::error_code ec;
        std::filesystem::create_directories(staging_dir, ec);
        const core::AudioFormat afmt = run.graph->audio()->format();
        const std::int64_t start_sample = core::time_to_sample(run.export_in, afmt.sample_rate);
        ExportCheckpoint cp = build_checkpoint(
            run, 0U, 0U, run.runtime->fps, /*next_video_frame_index=*/0U, /*total_video_frames=*/0U,
            start_sample, /*audio_pcm_frames=*/0U, std::nullopt, staging_dir, {}, {},
            staging_dir / "audio.pcm");
        {
          std::lock_guard<std::mutex> lock(mutex_);
          paused_checkpoint_ = std::move(cp);
        }
        res = detail::WavExportResult{ExportState::paused, {}, 0};
      }
    } else {
      res = run_muxed_export(run, std::move(video_encoder), target_w, target_h,
                             std::move(active_video_backend), subtitle_export);
    }

    if (res.state == ExportState::completed &&
        run.config.subtitle.sidecar_format != SubtitleSidecarFormat::none) {
      auto sidecars = detail::write_subtitle_sidecars(subtitle_export, run.output_path,
                                                      run.config.subtitle.sidecar_format);
      if (!sidecars) {
        res.state = ExportState::failed;
        res.error = sidecars.error();
      }
    }
    finish_with(res.state, res.error, res.bytes_written,
                /*force_complete_progress=*/res.state == ExportState::completed);
  }

  mutable std::mutex mutex_;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<EditorPipeline> graph_;
  EditorContent content_;
  ExportConfig config_;
  std::string draft_context_hash_;
  std::vector<std::string> extra_external_paths_;
  std::chrono::nanoseconds export_in_{0};
  std::chrono::nanoseconds export_out_{0};
  std::uint64_t epoch_ = 1;
  bool active_ = false;
  core::EpochSource epochs_{1};
  std::atomic<bool> cancel_requested_{false};
  std::atomic<bool> pause_requested_{false};
  std::atomic<bool> stop_requested_{false};
  std::optional<ExportCheckpoint> resume_checkpoint_;
  std::optional<ExportCheckpoint> paused_checkpoint_;
  ExportSnapshot snapshot_{};
  ProgressCallback progress_callback_;
  std::thread worker_;
  std::thread::id worker_id_{};
  bool joining_ = false;
  std::condition_variable worker_cv_;
};

YACutExporter::YACutExporter() : impl_(std::make_unique<Impl>()) {}

YACutExporter::~YACutExporter() = default;

void YACutExporter::set_progress_callback(ProgressCallback callback) {
  impl_->set_progress_callback(std::move(callback));
}

core::Status YACutExporter::start(ProgressCallback on_progress) {
  return impl_->start(std::move(on_progress));
}

core::Status YACutExporter::cancel() { return impl_->cancel(); }

core::Expected<ExportCheckpoint> YACutExporter::pause_and_checkpoint() {
  return impl_->pause_and_checkpoint();
}

core::Status YACutExporter::start_from_checkpoint(const ExportCheckpoint& checkpoint,
                                                  ProgressCallback on_progress) {
  return impl_->start_from_checkpoint(checkpoint, std::move(on_progress));
}

void YACutExporter::discard_checkpoint(const ExportCheckpoint& checkpoint) noexcept {
  detail::discard_checkpoint_files(checkpoint);
}

core::Status YACutExporter::wait() { return impl_->wait(); }

ExportSnapshot YACutExporter::snapshot() const { return impl_->snapshot(); }

bool YACutExporter::active() const noexcept { return impl_->active(); }

bool YACutExporter::running() const noexcept { return impl_->running(); }

core::Status YACutExporter::activate(std::shared_ptr<EditorRuntime> runtime,
                                     std::shared_ptr<EditorPipeline> graph, EditorContent content,
                                     ExportConfig config, std::uint64_t epoch,
                                     std::string draft_context_hash,
                                     std::vector<std::string> extra_external_paths) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch, std::move(draft_context_hash),
                         std::move(extra_external_paths));
}

void YACutExporter::update_draft_context(EditorContent content, std::string draft_context_hash,
                                         std::vector<std::string> extra_external_paths) {
  impl_->update_draft_context(std::move(content), std::move(draft_context_hash),
                              std::move(extra_external_paths));
}

core::Status YACutExporter::deactivate() { return impl_->deactivate(); }

}  // namespace yacut::editor
