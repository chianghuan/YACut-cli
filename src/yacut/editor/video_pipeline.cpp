// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/video_pipeline.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <unordered_map>
#include <utility>

#include "yacut/core/executor/thread_name.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/hal/surface.hpp"

namespace yacut::editor {
namespace {

struct ReadbackCpuTexture : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits readback_cpu_traits(std::uint32_t width, std::uint32_t height) {
  core::BufferTraits traits;
  traits.create = [width, height]() -> void* {
    auto* tex = new ReadbackCpuTexture{};
    tex->pixels.resize(static_cast<std::size_t>(width) * height * 4U, 0);
    tex->native_texture = tex->pixels.data();
    tex->width = width;
    tex->height = height;
    tex->format = hal::PixelFormat::bgra8;
    tex->kind = hal::TextureKind::cpu_buffer;
    tex->color = hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                hal::BitDepth::bit8};
    return hal::to_texture_payload(tex);
  };
  traits.destroy = [](void* ptr) { delete hal::texture_storage_cast<ReadbackCpuTexture>(ptr); };
  return traits;
}

// 非直通 Surface 适配器：当编辑器使用 GPU 渲染器而预览 Surface 不支持直通（如 GDI/Mock/第三方）时，
// 在呈现边界通过 IGpuContext::readback() 回读为 cpu_buffer BGRA8 后再交给底层 presenter。
class ReadbackPresenterAdapter final : public core::IFramePresenter {
 public:
  ReadbackPresenterAdapter(hal::IRenderer& renderer, core::IFramePresenter& inner) noexcept
      : renderer_(renderer), inner_(inner) {}

  core::Status present(const core::VideoToken& token, const core::FrameRef& frame) override {
    const auto* tex = frame.as<hal::GpuTexture>();
    if (tex == nullptr || tex->kind == hal::TextureKind::cpu_buffer) {
      return inner_.present(token, frame);
    }
    if (tex->kind != hal::TextureKind::native_texture || tex->width == 0 || tex->height == 0) {
      return core::ErrorCode::unsupported_format;
    }

    core::FrameBufferPool& pool = pool_for(tex->width, tex->height);
    core::BufferHandle handle = pool.acquire();
    if (!handle.valid()) {
      return core::ErrorCode::render_failed;
    }
    auto* dst = hal::texture_storage_cast<ReadbackCpuTexture>(handle.data());
    dst->color = tex->color;
    const hal::ReadbackTarget target{dst->pixels.data(), 0, tex->width, tex->height,
                                     hal::PixelFormat::bgra8};
    if (const core::Status st = renderer_.context().readback(frame, target); !st.ok()) {
      return st;
    }
    return inner_.present(token, core::FrameRef(std::move(handle)));
  }

 private:
  core::FrameBufferPool& pool_for(std::uint32_t width, std::uint32_t height) {
    const std::uint64_t key = (static_cast<std::uint64_t>(width) << 32U) | height;
    std::lock_guard<std::mutex> lock(pool_mutex_);
    auto it = pools_.find(key);
    if (it == pools_.end()) {
      it = pools_.emplace(key, std::make_unique<core::FrameBufferPool>(
                                   readback_cpu_traits(width, height), 4))
               .first;
    }
    return *it->second;
  }

  hal::IRenderer& renderer_;
  core::IFramePresenter& inner_;
  std::mutex pool_mutex_;
  std::unordered_map<std::uint64_t, std::unique_ptr<core::FrameBufferPool>> pools_;
};

std::vector<core::TrackId> collect_video_tracks(const core::Timeline& video_timeline) {
  std::vector<core::TrackId> tracks;
  tracks.reserve(video_timeline.clips().size());
  for (const core::Clip& clip : video_timeline.clips()) {
    if (!clip.offline) {
      tracks.push_back(clip.track);
    }
  }
  std::sort(tracks.begin(), tracks.end());
  tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
  return tracks;
}

}  // namespace

VideoPipeline::VideoPipeline(EditorRuntime& runtime, hal::IRenderer& renderer,
                             core::IFramePresenter* preview_presenter)
    : runtime_(runtime), renderer_(renderer), preview_presenter_(preview_presenter) {
  RenderGraphConfig cfg;
  cfg.session_config.soft_max_decoders = runtime_.decode_session_soft_limit;
  evaluator_ = std::make_unique<RenderGraphEvaluator>(runtime_, renderer_, cfg);
}

VideoPipeline::~VideoPipeline() { shutdown(); }

void VideoPipeline::rebuild_sink(
    core::ExportSink::TransparentFrameFactory export_transparent_factory) {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  if (export_sink_ != nullptr) {
    export_sink_->abort();
  }
  sink_.reset();
  export_sink_.reset();

  if (preview_presenter_ != nullptr) {
    sink_ = std::make_unique<core::PreviewSink>(
        "editor.sink", runtime_.present, *preview_presenter_, core::PreviewSink::NowFn{},
        &runtime_.present_timer);
  } else if (export_committer_ != nullptr) {
    export_sink_ = std::make_unique<core::ExportSink>(
        "editor.export_sink", runtime_.present, *export_committer_, core::TokenId{0},
        std::chrono::nanoseconds::zero(), false, std::move(export_transparent_factory));
  }
  sync_sink_metrics();
  sink_initialized_ = true;
}

void VideoPipeline::sync_sink_metrics() noexcept {
  if (sink_ != nullptr) {
    sink_->set_metrics(runtime_.metrics);
  }
  if (export_sink_ != nullptr) {
    export_sink_->set_metrics(runtime_.metrics);
  }
}

core::RenderPlan VideoPipeline::build_plan_for_token(const core::VideoToken& token) {
  const core::EffectParamsVersion::Snapshot params_snap = runtime_.params.acquire();
  std::lock_guard<std::mutex> lock(plan_mutex_);
  core::SequenceSpec spec;
  spec.timeline = &video_timeline_;
  spec.canvas_width = content_snapshot_.canvas_width;
  spec.canvas_height = content_snapshot_.canvas_height;
  spec.version = spec_version_;
  spec.effect_params = params_snap.get();
  return plan_builder_.build(spec, token.timeline_ts);
}

core::Task<core::VideoResult> VideoPipeline::execute(const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::VideoResult::cancelled();
  }
  if (evaluator_ == nullptr) {
    co_return core::VideoResult::failed(core::ExecError::execution_failed);
  }

  const core::RenderPlan plan = build_plan_for_token(token);
  core::Executor& fg_exec =
      (renderer_.color_convert_renderer() != nullptr)
          ? static_cast<core::Executor&>(renderer_.context().executor())
          : static_cast<core::Executor&>(runtime_.render);

  core::VideoResult frame =
      co_await core::execute_render_plan(plan, token, *evaluator_, fg_exec, runtime_.metrics);

  if (sink_ != nullptr) {
    co_return co_await sink_->consume(token, std::move(frame));
  }
  if (export_sink_ != nullptr) {
    co_return co_await export_sink_->consume(token, std::move(frame));
  }
  co_return frame;
}

VideoCompileResult VideoPipeline::compile(const PlayerContent& content) {
  VideoCompileResult result;
  const core::Timeline next_video_timeline = content.video_timeline();
  const std::vector<core::TrackId> next_tracks = collect_video_tracks(next_video_timeline);
  result.tracks = next_tracks;

  // 轻量源可用性校验（不提前打开任何解码器与文件句柄，保持不重叠轨零资源占用）。
  for (const core::Clip& clip : next_video_timeline.clips()) {
    if (clip.offline) {
      continue;
    }
    const auto it = content.sources.find(clip.source);
    if (it == content.sources.end() || it->second.path.empty() ||
        !std::filesystem::exists(std::filesystem::path(it->second.path))) {
      result.status = core::ErrorCode::invalid_argument;
      return result;
    }
  }

  // 统计复用 / 新增 / 移除轨道数。
  for (core::TrackId t : active_tracks_) {
    if (!std::binary_search(next_tracks.begin(), next_tracks.end(), t)) {
      ++result.removed_tracks;
    }
  }
  for (core::TrackId t : next_tracks) {
    if (std::binary_search(active_tracks_.begin(), active_tracks_.end(), t)) {
      ++result.reused_tracks;
    } else {
      ++result.created_tracks;
    }
  }

  std::unordered_map<core::SourceId, SourceEntry> previous_sources;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    previous_sources = content_snapshot_.sources;
    content_snapshot_ = content;
    video_timeline_ = next_video_timeline;
    video_timeline_snapshot_ = std::make_shared<const core::Timeline>(next_video_timeline);
    active_tracks_ = next_tracks;
    ++spec_version_;
    plan_builder_.invalidate();
  }

  if (evaluator_ != nullptr) {
    // 换草稿时推进会话代次，以 (clip_id, path) 为准保留热会话并重绑新 SourceId，
    // 同时清理不匹配的空闲会话与旧图缓存，彻底杜绝换草稿串画。
    std::unordered_map<core::ClipId, std::pair<core::SourceId, std::string>> next_clip_sources;
    next_clip_sources.reserve(next_video_timeline.clips().size());
    for (const core::Clip& clip : next_video_timeline.clips()) {
      if (clip.offline || clip.is_image) {
        continue;
      }
      if (const auto src_it = content.sources.find(clip.source); src_it != content.sources.end()) {
        next_clip_sources.emplace(clip.id, std::pair{clip.source, src_it->second.path});
      }
    }
    evaluator_->retain_and_rebind_sessions(
        [&next_clip_sources, &previous_sources](
            core::ClipId clip_id, core::SourceId old_source_id) -> std::optional<core::SourceId> {
          const auto next_it = next_clip_sources.find(clip_id);
          if (next_it == next_clip_sources.end()) {
            return std::nullopt;
          }
          const auto prev_it = previous_sources.find(old_source_id);
          if (prev_it == previous_sources.end() ||
              prev_it->second.path != next_it->second.second) {
            return std::nullopt;
          }
          return next_it->second.first;
        });
    evaluator_->clear_image_cache();
    evaluator_->set_sources(content.sources);
    evaluator_->set_track_count(next_tracks.size());
  }

  {
    std::lock_guard<std::mutex> lock(prewarm_throttle_mutex_);
    prewarm_has_last_ = false;
  }

  if (!sink_initialized_) {
    rebuild_sink();
  } else {
    sync_sink_metrics();
  }

  return result;
}

core::Status VideoPipeline::attach_preview_sink(core::IFramePresenter& presenter,
                                                bool direct_gpu_passthrough) {
  // 先保活旧适配器，待 rebuild_sink() 销毁引用它的旧 sink_ 后再释放。
  std::unique_ptr<core::IFramePresenter> old_adapter = std::move(presenter_adapter_);
  if (!direct_gpu_passthrough && renderer_.color_convert_renderer() != nullptr) {
    presenter_adapter_ = std::make_unique<ReadbackPresenterAdapter>(renderer_, presenter);
    preview_presenter_ = presenter_adapter_.get();
  } else {
    preview_presenter_ = &presenter;
  }
  export_committer_ = nullptr;
  rebuild_sink();
  return {};
}

core::Status VideoPipeline::attach_export_sink(
    core::IFrameCommitter& committer,
    core::ExportSink::TransparentFrameFactory transparent_frame) {
  std::unique_ptr<core::IFramePresenter> old_adapter = std::move(presenter_adapter_);
  preview_presenter_ = nullptr;
  export_committer_ = &committer;
  rebuild_sink(std::move(transparent_frame));
  return {};
}

void VideoPipeline::detach_sink() noexcept {
  preview_presenter_ = nullptr;
  export_committer_ = nullptr;
  if (sink_initialized_) {
    rebuild_sink();
  }
  presenter_adapter_.reset();
}

void VideoPipeline::abort_in_flight(bool permanent) noexcept {
  if (permanent && sink_ != nullptr) {
    sink_->abort();
  }
  if (permanent && export_sink_ != nullptr) {
    export_sink_->abort();
  }
  if (evaluator_ != nullptr) {
    evaluator_->abort_in_flight(permanent);
  }
}

void VideoPipeline::shutdown() noexcept {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  if (export_sink_ != nullptr) {
    export_sink_->abort();
  }
  sink_.reset();
  export_sink_.reset();
  preview_presenter_ = nullptr;
  presenter_adapter_.reset();
  export_committer_ = nullptr;
  sink_initialized_ = false;
  if (evaluator_ != nullptr) {
    evaluator_->shutdown();
  }
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    active_tracks_.clear();
  }
}

std::uint64_t VideoPipeline::total_reader_seeks() const noexcept {
  return evaluator_ != nullptr ? evaluator_->total_reader_seeks() : 0;
}

std::uint64_t VideoPipeline::total_decoder_flushes() const noexcept {
  return evaluator_ != nullptr ? evaluator_->total_decoder_flushes() : 0;
}

bool VideoPipeline::should_dispatch_prewarm(std::chrono::nanoseconds playhead, int direction,
                                            bool keyframe_scrub_mode,
                                            bool include_now_clips, double speed) noexcept {
  if (evaluator_ == nullptr) {
    return false;
  }
  const int dir = direction < 0 ? -1 : 1;

  std::shared_ptr<const core::Timeline> timeline_snap;
  std::uint64_t current_ver = 0;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    timeline_snap = video_timeline_snapshot_;
    current_ver = spec_version_;
  }
  if (!timeline_snap || timeline_snap->clips().empty()) {
    return false;
  }

  constexpr std::chrono::nanoseconds kPrewarmStep = std::chrono::milliseconds(80);
  if (!include_now_clips) {
    std::lock_guard<std::mutex> lock(prewarm_throttle_mutex_);
    if (prewarm_has_last_ && last_prewarm_spec_version_ == current_ver &&
        last_prewarm_direction_ == dir && last_prewarm_keyframe_mode_ == keyframe_scrub_mode &&
        std::llabs((playhead - last_prewarm_playhead_).count()) < kPrewarmStep.count()) {
      return false;
    }
  }

  if (!evaluator_->needs_prewarm_work(*timeline_snap, playhead, dir, keyframe_scrub_mode,
                                      include_now_clips, speed)) {
    std::lock_guard<std::mutex> lock(prewarm_throttle_mutex_);
    last_prewarm_playhead_ = playhead;
    last_prewarm_direction_ = dir;
    last_prewarm_keyframe_mode_ = keyframe_scrub_mode;
    last_prewarm_spec_version_ = current_ver;
    prewarm_has_last_ = true;
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(prewarm_throttle_mutex_);
    last_prewarm_playhead_ = playhead;
    last_prewarm_direction_ = dir;
    last_prewarm_keyframe_mode_ = keyframe_scrub_mode;
    last_prewarm_spec_version_ = current_ver;
    prewarm_has_last_ = true;
  }
  return true;
}

core::Task<core::Status> VideoPipeline::prewarm_async(core::TokenContext ctx,
                                                      std::chrono::nanoseconds playhead,
                                                      int direction, bool keyframe_scrub_mode,
                                                      bool include_now_clips, double speed) {
  if (ctx.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  if (evaluator_ == nullptr) {
    co_return core::ErrorCode::not_ready;
  }
  std::shared_ptr<const core::Timeline> timeline_snap;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    timeline_snap = video_timeline_snapshot_;
  }
  if (!timeline_snap || timeline_snap->clips().empty()) {
    co_return core::Status{};
  }

  const int dir = direction < 0 ? -1 : 1;
  co_await core::schedule_on(runtime_.prewarm);
  if (ctx.cancelled()) {
    co_return core::ErrorCode::cancelled;
  }
  evaluator_->prewarm_window(*timeline_snap, playhead, dir, keyframe_scrub_mode, include_now_clips,
                             ctx.cancel, ctx.epoch, speed);
  co_return ctx.cancelled() ? core::ErrorCode::cancelled : core::Status{};
}

pipeline::ClipSessionStats VideoPipeline::session_stats() const noexcept {
  return evaluator_ != nullptr ? evaluator_->session_stats() : pipeline::ClipSessionStats{};
}

pipeline::ClipSessionState VideoPipeline::session_state(core::ClipId clip_id) const noexcept {
  return evaluator_ != nullptr ? evaluator_->session_state(clip_id)
                               : pipeline::ClipSessionState::cold;
}

void VideoPipeline::quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) {
  if (evaluator_ != nullptr) {
    evaluator_->quiesce(epoch, target);
  }
}

core::Status VideoPipeline::reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) {
  if (evaluator_ == nullptr) {
    return {};
  }
  PlayerContent snap;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    snap = content_snapshot_;
  }
  return evaluator_->reset_local(snap, epoch, target);
}

void VideoPipeline::resume(std::uint64_t epoch) {
  if (evaluator_ != nullptr) {
    evaluator_->resume(epoch);
  }
}

core::Status VideoPipeline::position_sources(std::uint64_t epoch, std::chrono::nanoseconds target,
                                         bool force_reposition) {
  const core::ScrubHint active_hint = std::exchange(scrub_hint_, core::ScrubHint{});
  if (evaluator_ == nullptr) {
    return {};
  }
  PlayerContent snap;
  {
    std::lock_guard<std::mutex> lock(plan_mutex_);
    snap = content_snapshot_;
  }
  return evaluator_->position_sources(snap, epoch, target, active_hint, force_reposition);
}

}  // namespace yacut::editor
