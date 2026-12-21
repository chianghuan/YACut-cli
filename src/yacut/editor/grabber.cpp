// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/grabber.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/coroutine/detached.hpp"
#include "yacut/core/coroutine/sync_wait.hpp"
#include "yacut/core/runtime/buffer_pool.hpp"
#include "yacut/core/runtime/epoch_source.hpp"
#include "yacut/core/runtime/frame_output.hpp"
#include "yacut/core/runtime/token_admission.hpp"
#include "yacut/core/runtime/video_token.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/grab_common.hpp"
#include "yacut/editor/editor_pipeline.hpp"
#include "yacut/editor/subtitle_overlay_renderer.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;
using detail::GrabBatchSignal;

constexpr std::size_t kGrabBatchAdmissionCapacity = 4;

core::Task<void> run_grab_video_token(std::shared_ptr<EditorPipeline> graph,
                                      std::shared_ptr<GrabBatchSignal> signal,
                                      core::VideoToken token,
                                      core::TokenAdmission::Slot slot) {
  const core::VideoResult result = co_await graph->video().execute(token);
  slot.release();
  // 在唤醒调用线程前释放 EditorPipeline，避免 ~EditorPipeline() 在工作线程晚于 ~EditorRuntime() 运行。
  graph.reset();
  {
    std::lock_guard<std::mutex> lock(signal->mutex);
    if (!signal->failed) {
      if (result.status == core::ExecStatus::cancelled) {
        signal->failed = true;
        signal->failure_status = ErrorCode::cancelled;
      } else if (result.status == core::ExecStatus::failed) {
        signal->failed = true;
        signal->failure_status = ErrorCode::decode_failed;
      }
    }
    if (signal->in_flight > 0) {
      --signal->in_flight;
    }
  }
  signal->cv.notify_all();
  co_return;
}

struct GrabCpuTexture : hal::GpuTexture {
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits black_texture_traits(std::uint32_t width, std::uint32_t height) {
  core::BufferTraits traits;
  traits.create = [width, height]() -> void* {
    auto* tex = new GrabCpuTexture{};
    tex->pixels.resize(static_cast<std::size_t>(width) * height * 4U, 0);
    auto* words = reinterpret_cast<std::uint32_t*>(tex->pixels.data());
    std::fill_n(words, static_cast<std::size_t>(width) * height, 0xFF000000U);
    tex->native_texture = tex->pixels.data();
    tex->width = width;
    tex->height = height;
    tex->format = hal::PixelFormat::bgra8;
    tex->kind = hal::TextureKind::cpu_buffer;
    return hal::to_texture_payload(tex);
  };
  traits.destroy = [](void* ptr) { delete hal::texture_storage_cast<GrabCpuTexture>(ptr); };
  return traits;
}

}  // namespace

GrabSize resolve_grab_size(std::uint32_t req_width, std::uint32_t req_height,
                           std::uint32_t canvas_width, std::uint32_t canvas_height,
                           bool align_even) noexcept {
  if (canvas_width == 0 || canvas_height == 0) {
    return GrabSize{0, 0};
  }
  std::uint32_t w = 0;
  std::uint32_t h = 0;
  if (req_width == 0 && req_height == 0) {
    w = canvas_width;
    h = canvas_height;
  } else if (req_width > 0 && req_height == 0) {
    w = req_width;
    const double scaled = static_cast<double>(req_width) * static_cast<double>(canvas_height) /
                          static_cast<double>(canvas_width);
    h = align_even ? detail::round_to_even_min2(scaled)
                   : static_cast<std::uint32_t>(std::max<std::int64_t>(1, std::llround(scaled)));
  } else if (req_width == 0 && req_height > 0) {
    h = req_height;
    const double scaled = static_cast<double>(req_height) * static_cast<double>(canvas_width) /
                          static_cast<double>(canvas_height);
    w = align_even ? detail::round_to_even_min2(scaled)
                   : static_cast<std::uint32_t>(std::max<std::int64_t>(1, std::llround(scaled)));
  } else {
    w = req_width;
    h = req_height;
  }
  if (align_even) {
    w = detail::align_even_min2(w);
    h = detail::align_even_min2(h);
  }
  return GrabSize{w, h};
}

class YACutGrabber::Impl {
 public:
  struct CaptureCommitter final : public core::IFrameCommitter {
    core::FrameRef captured;
    std::function<core::Status(const core::VideoToken&, const core::FrameRef&)> on_commit;
    core::Status commit(const core::VideoToken& token, const core::FrameRef& frame) override {
      if (on_commit) {
        return on_commit(token, frame);
      }
      captured = frame;
      return {};
    }
  };

  ~Impl() { static_cast<void>(deactivate()); }

  bool active() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
  }

  bool batch_running() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return batch_.running_locked();
  }

  Status cancel_batch() noexcept {
    std::shared_ptr<GrabBatchSignal> sig;
    std::shared_ptr<EditorPipeline> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sig = batch_.active_signal_locked();
      graph = graph_;
    }
    if (!sig) {
      return {};
    }
    detail::BatchWorkerController::request_cancel_signal(sig);
    epochs_.advance();
    if (graph) {
      graph->abort_in_flight(/*permanent=*/false);
    }
    return {};
  }

  Status wait_batch() { return batch_.wait(mutex_); }

  Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<EditorPipeline> graph,
                  EditorContent content, GrabberConfig config, std::uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!runtime || !graph || content.canvas_width == 0 || content.canvas_height == 0) {
      return ErrorCode::invalid_argument;
    }

    encoders_ = detail::create_image_encoders(&runtime->backends, config.preferred_image_encoder);
    if (encoders_.empty()) {
      return ErrorCode::not_ready;
    }

    black_pool_ = std::make_unique<core::FrameBufferPool>(
        black_texture_traits(content.canvas_width, content.canvas_height),
        kGrabBatchAdmissionCapacity);
    committer_.captured.reset();

    core::FrameBufferPool* pool_ptr = black_pool_.get();
    const Status attached = graph->video().attach_export_sink(
        committer_, [pool_ptr]() -> core::FrameRef {
          return core::FrameRef(pool_ptr->acquire());
        });
    if (!attached.ok()) {
      black_pool_.reset();
      encoders_.clear();
      return attached;
    }

    runtime_ = std::move(runtime);
    graph_ = std::move(graph);
    content_ = std::move(content);
    config_ = std::move(config);
    subtitle_renderer_ = std::make_unique<SubtitleOverlayRenderer>(*runtime_);
    current_epoch_ = epoch > 0 ? epoch : 1;
    epochs_.advance();
    next_token_id_ = 1;
    has_grabbed_ = false;
    active_ = true;
    return {};
  }

  void update_content(EditorContent content) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
      return;
    }
    const bool canvas_changed =
        (content.canvas_width != content_.canvas_width ||
         content.canvas_height != content_.canvas_height);
    content_ = std::move(content);
    has_grabbed_ = false;
    if (canvas_changed && graph_) {
      graph_->video().detach_sink();
      black_pool_ = std::make_unique<core::FrameBufferPool>(
          black_texture_traits(content_.canvas_width, content_.canvas_height),
          kGrabBatchAdmissionCapacity);
      core::FrameBufferPool* pool_ptr = black_pool_.get();
      static_cast<void>(graph_->video().attach_export_sink(
          committer_, [pool_ptr]() -> core::FrameRef {
            return core::FrameRef(pool_ptr->acquire());
          }));
    }
  }

  Status deactivate() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (batch_.on_worker_thread_locked()) {
        return ErrorCode::invalid_argument;
      }
      if (!active_ && !batch_.busy_locked()) {
        return {};
      }
      active_ = false;
    }
    static_cast<void>(cancel_batch());
    static_cast<void>(wait_batch());
    std::lock_guard<std::mutex> lock(mutex_);
    if (graph_) {
      graph_->video().detach_sink();
    }
    committer_.on_commit = nullptr;
    committer_.captured.reset();
    subtitle_renderer_.reset();
    black_pool_.reset();
    encoders_.clear();
    graph_.reset();
    runtime_.reset();
    batch_.reset_idle_locked();
    has_grabbed_ = false;
    return {};
  }

  Expected<GrabbedFrame> grab_locked(std::chrono::nanoseconds pts, const GrabOptions& options) {
    if (!active_ || !graph_ || !runtime_) {
      return ErrorCode::not_ready;
    }
    if (batch_.running_locked()) {
      return ErrorCode::invalid_argument;
    }
    if (pts < std::chrono::nanoseconds::zero()) {
      return ErrorCode::invalid_argument;
    }

    const GrabSize target_size = resolve_grab_size(
        options.width, options.height, content_.canvas_width, content_.canvas_height,
        options.align_even);
    if (target_size.width == 0 || target_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    // 统一走 VideoPipeline 代次屏障：由 VideoPipeline 结合容器关键帧索引与解码器游标自动判定
    // 同 GOP 前向续解（免 seek/免 flush）或跨 GOP/回退硬定位；首次抓取与关键帧模式强制定位。
    current_epoch_ = epochs_.advance();
    const bool force_reposition = !has_grabbed_ || options.keyframe_only;
    graph_->video().quiesce(current_epoch_, pts);
    if (const Status positioned =
            graph_->video().position_sources(current_epoch_, pts, force_reposition);
        !positioned.ok()) {
      return positioned.error();
    }
    if (const Status reset = graph_->video().reset_local(current_epoch_, pts); !reset.ok()) {
      return reset.error();
    }
    graph_->video().resume(current_epoch_);

    const core::TokenId token_id = next_token_id_++;
    if (auto* sink = graph_->video().export_sink(); sink != nullptr) {
      sink->resume(token_id, std::chrono::nanoseconds::zero(), false);
    }

    committer_.captured.reset();
    core::VideoToken token;
    token.context.id = token_id;
    token.context.epoch = current_epoch_;
    token.context.speed = 1.0;
    token.context.output_kind = core::OutputKind::export_;
    token.context.cancel = epochs_.view();
    token.context.clock = nullptr;
    token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
    token.timeline_ts = pts;
    token.keyframe_only = options.keyframe_only;

    const core::VideoResult result = core::sync_wait(graph_->video().execute(token));
    if (result.status == core::ExecStatus::cancelled) {
      return ErrorCode::cancelled;
    }
    if (result.status == core::ExecStatus::failed || !committer_.captured.valid()) {
      return ErrorCode::decode_failed;
    }

    const auto* gpu_tex = committer_.captured.as<hal::GpuTexture>();
    if (gpu_tex == nullptr || gpu_tex->native_texture == nullptr || gpu_tex->width == 0 ||
        gpu_tex->height == 0) {
      committer_.captured.reset();
      return ErrorCode::decode_failed;
    }

    GrabbedFrame out;
    out.expect_pts = pts;
    out.actual_pts = pts;
    const hal::ColorInfo srgb_out{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                  hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                  hal::BitDepth::bit8, hal::AlphaMode::premultiplied};
    std::shared_ptr<const core::BakedColorLut3D> output_lut;
    if (runtime_ != nullptr && runtime_->color_backend != nullptr) {
      output_lut = runtime_->color_backend->bake_output_lut(runtime_->working_primaries, srgb_out);
    }
    std::vector<std::uint8_t> readback_scratch;
    const Status rb_st = detail::readback_or_copy_bgra_frame(
        graph_->renderer().context(), committer_.captured, gpu_tex->width, gpu_tex->height,
        target_size, options.fill_mode, out, readback_scratch, std::move(output_lut));
    committer_.captured.reset();
    if (!rb_st.ok()) {
      return rb_st.error();
    }
    if (subtitle_renderer_ != nullptr) {
      if (const auto sub = subtitle_renderer_->render_at(pts, out.width, out.height);
          sub.has_value() && sub->valid()) {
        composite_subtitle_overlay_bgra_cpu(out.pixels.data(), out.width, out.height, out.stride,
                                            sub->desc, srgb_out, /*preserve_alpha=*/false);
      }
    }

    has_grabbed_ = !options.keyframe_only;
    return out;
  }

  Expected<GrabbedFrame> grab(std::chrono::nanoseconds pts, const GrabOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    return grab_locked(pts, options);
  }

  Status save_locked(std::chrono::nanoseconds pts, std::string_view output_path,
                     const GrabSaveOptions& options) {
    if (!active_ || encoders_.empty()) {
      return ErrorCode::not_ready;
    }
    if (output_path.empty()) {
      return ErrorCode::invalid_argument;
    }
    GrabOptions grab_opts = options.grab;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }
    Expected<GrabbedFrame> frame = grab_locked(pts, grab_opts);
    if (!frame) {
      return frame.error();
    }
    const hal::ImageEncodeOptions enc_opts = detail::make_image_encode_options(
        options.format, options.jpeg_quality, options.webp_quality, options.webp_lossless,
        options.color);
    return detail::encode_image_to_file(encoders_, detail::make_image_input(frame.value()),
                                        output_path, enc_opts);
  }

  Status save(std::chrono::nanoseconds pts, std::string_view output_path,
              const GrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    return save_locked(pts, output_path, options);
  }

  using RequestSlot = detail::GrabRequestSlot;
  using TimestampGroup = detail::GrabTimestampGroup;

  // 同 epoch 升序多槽流水批量抓帧核心（供同步 save_batch / save_contact_sheet 与异步 grab_batch_async 共用）：
  // - 仅在批次起点执行一次代次屏障，随后以 4 槽 TokenAdmission 连续派发同 epoch Token；
  // - ClipDecoder 内部依据 pts 与 KeyframeIndex 自动选择同 GOP 续解或跨 GOP 关键帧跳转；
  // - ExportSink 在 present Strand 上按 TokenId 保序回调 on_group_frame，实现解码/合成与回读/消费并行重叠。
  Status execute_batch_pipeline(
      const std::shared_ptr<EditorRuntime>& runtime, const std::shared_ptr<EditorPipeline>& graph,
      const std::vector<TimestampGroup>& groups, const GrabSize& target_size,
      const GrabOptions& options, bool initial_force_reposition, std::uint64_t batch_epoch,
      core::TokenId first_token_id, const std::shared_ptr<GrabBatchSignal>& signal,
      std::size_t& out_committed_groups,
      const std::function<Status(const TimestampGroup&, GrabbedFrame)>& on_group_frame) {
    out_committed_groups = 0;

    {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (signal->cancel_requested) {
        return ErrorCode::cancelled;
      }
    }

    graph->video().quiesce(batch_epoch, groups.front().effective_pts);
    if (const Status positioned = graph->video().position_sources(
            batch_epoch, groups.front().effective_pts, initial_force_reposition);
        !positioned.ok()) {
      return positioned;
    }
    if (const Status reset = graph->video().reset_local(batch_epoch, groups.front().effective_pts);
        !reset.ok()) {
      return reset;
    }
    graph->video().resume(batch_epoch);

    if (auto* sink = graph->video().export_sink(); sink != nullptr) {
      sink->resume(first_token_id, std::chrono::nanoseconds::zero(), false);
    }

    std::vector<std::uint8_t> readback_scratch;
    hal::IGpuContext& gpu_ctx = graph->renderer().context();

    committer_.captured.reset();
    committer_.on_commit = [&](const core::VideoToken& token,
                               const core::FrameRef& frame) -> Status {
      auto record_failure = [&](Status err) -> Status {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (!signal->failed) {
          signal->failed = true;
          signal->failure_status = err;
        }
        return err;
      };
      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (signal->cancel_requested) {
          return ErrorCode::cancelled;
        }
      }
      if (token.context.id < first_token_id ||
          token.context.id >= first_token_id + groups.size()) {
        return record_failure(ErrorCode::decode_failed);
      }
      const std::size_t gidx = static_cast<std::size_t>(token.context.id - first_token_id);
      const auto* gpu_tex = frame.as<hal::GpuTexture>();
      if (gpu_tex == nullptr || gpu_tex->native_texture == nullptr || gpu_tex->width == 0 ||
          gpu_tex->height == 0) {
        return record_failure(ErrorCode::decode_failed);
      }

      GrabbedFrame out;
      out.expect_pts = groups[gidx].effective_pts;
      out.actual_pts = groups[gidx].effective_pts;
      const hal::ColorInfo srgb_out{hal::ColorPrimaries::bt709, hal::TransferFunction::srgb,
                                    hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                    hal::BitDepth::bit8, hal::AlphaMode::premultiplied};
      std::shared_ptr<const core::BakedColorLut3D> batch_lut;
      if (runtime != nullptr && runtime->color_backend != nullptr) {
        batch_lut = runtime->color_backend->bake_output_lut(runtime->working_primaries, srgb_out);
      }
      Status st = detail::readback_or_copy_bgra_frame(
          gpu_ctx, frame, gpu_tex->width, gpu_tex->height, target_size, options.fill_mode, out,
          readback_scratch, std::move(batch_lut));
      if (st.ok() && subtitle_renderer_ != nullptr) {
        if (const auto sub = subtitle_renderer_->render_at(groups[gidx].effective_pts, out.width,
                                                           out.height);
            sub.has_value() && sub->valid()) {
          composite_subtitle_overlay_bgra_cpu(out.pixels.data(), out.width, out.height, out.stride,
                                              sub->desc, srgb_out, /*preserve_alpha=*/false);
        }
      }
      if (st.ok()) {
        st = on_group_frame(groups[gidx], std::move(out));
      }
      if (!st.ok()) {
        return record_failure(st);
      }
      ++out_committed_groups;
      return {};
    };

    struct CommitterHookGuard {
      CaptureCommitter* committer = nullptr;
      ~CommitterHookGuard() {
        if (committer != nullptr) {
          committer->on_commit = nullptr;
          committer->captured.reset();
        }
      }
    } hook_guard{&committer_};

    core::TokenAdmission admission(kGrabBatchAdmissionCapacity);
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

      core::VideoToken token;
      token.context.id = first_token_id + issued;
      token.context.epoch = batch_epoch;
      token.context.speed = 1.0;
      token.context.output_kind = core::OutputKind::export_;
      token.context.cancel = epochs_.view();
      token.context.clock = nullptr;
      token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
      token.timeline_ts = groups[issued].effective_pts;
      token.keyframe_only = options.keyframe_only;

      core::Expected<core::TokenAdmission::Slot> acquired = admission.try_acquire(token);
      if (!acquired) {
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->cv.wait_for(lock, std::chrono::milliseconds(5), [&] {
          return admission.available() > 0 || signal->failed || signal->cancel_requested;
        });
        continue;
      }
      ++issued;

      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        ++signal->in_flight;
      }
      core::dispatch_on(
          runtime->token,
          run_grab_video_token(graph, signal, token, std::move(acquired).value()));
    }

    if (!run_error.ok()) {
      epochs_.advance();
      graph->abort_in_flight(/*permanent=*/false);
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
      const std::vector<std::chrono::nanoseconds>& timestamps, const GrabOptions& options,
      const std::function<Status(const TimestampGroup&, GrabbedFrame)>& on_group_frame) {
    if (!active_ || !graph_ || !runtime_) {
      return ErrorCode::not_ready;
    }
    if (batch_.running_locked() || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    const GrabSize target_size = resolve_grab_size(
        options.width, options.height, content_.canvas_width, content_.canvas_height,
        options.align_even);
    if (target_size.width == 0 || target_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    const std::vector<TimestampGroup> groups =
        detail::build_grab_timestamp_groups(timestamps, content_.duration);
    current_epoch_ = epochs_.advance();
    const bool force_reposition = !has_grabbed_ || options.keyframe_only;
    const core::TokenId first_token_id = next_token_id_;
    next_token_id_ += groups.size();

    auto signal = std::make_shared<GrabBatchSignal>();
    std::size_t committed_groups = 0;
    const Status st = execute_batch_pipeline(runtime_, graph_, groups, target_size, options,
                                             force_reposition, current_epoch_, first_token_id,
                                             signal, committed_groups, on_group_frame);
    has_grabbed_ = st.ok() && !options.keyframe_only;
    return st;
  }

  Status grab_batch_async(const std::vector<std::chrono::nanoseconds>& timestamps,
                          GrabBatchItemCallback on_item, GrabBatchFinishCallback on_finish,
                          const GrabOptions& options) {
    detail::BatchWorkerController::LaunchTicket ticket;
    std::shared_ptr<EditorRuntime> runtime;
    std::shared_ptr<EditorPipeline> graph;
    std::vector<TimestampGroup> groups;
    GrabSize target_size{};
    bool force_reposition = true;
    std::uint64_t batch_epoch = 1;
    core::TokenId first_token_id = 1;
    const std::size_t requested_count = timestamps.size();

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_ || !graph_ || !runtime_) {
        return ErrorCode::not_ready;
      }
      if (batch_.busy_locked() || timestamps.empty()) {
        return ErrorCode::invalid_argument;
      }
      // on_finish 在批处理线程上执行；禁止在回调内再次启动批次，否则会自我 join。
      if (batch_.on_worker_thread_locked()) {
        return ErrorCode::invalid_argument;
      }
      target_size = resolve_grab_size(options.width, options.height, content_.canvas_width,
                                      content_.canvas_height, options.align_even);
      if (target_size.width == 0 || target_size.height == 0) {
        return ErrorCode::invalid_argument;
      }

      groups = detail::build_grab_timestamp_groups(timestamps, content_.duration);
      current_epoch_ = epochs_.advance();
      batch_epoch = current_epoch_;
      force_reposition = !has_grabbed_ || options.keyframe_only;
      first_token_id = next_token_id_;
      next_token_id_ += groups.size();

      runtime = runtime_;
      graph = graph_;
      ticket = batch_.begin_launch_locked();
    }

    std::shared_ptr<GrabBatchSignal> signal = ticket.signal;
    return batch_.launch(
        mutex_, std::move(ticket),
        [this, runtime = std::move(runtime), graph = std::move(graph), signal = std::move(signal),
         groups = std::move(groups), target_size, options, force_reposition, batch_epoch,
         first_token_id, requested_count, on_item = std::move(on_item),
         on_finish = std::move(on_finish)]() mutable {
          std::size_t completed_items = 0;
          std::size_t committed_groups = 0;

          const Status status = execute_batch_pipeline(
              runtime, graph, groups, target_size, options, force_reposition, batch_epoch,
              first_token_id, signal, committed_groups,
              [&](const TimestampGroup& group, GrabbedFrame frame) -> Status {
                return detail::dispatch_batch_group_items(group.requests, std::move(frame), *signal,
                                                          on_item, completed_items);
              });

          GrabBatchSummary summary;
          summary.status = status;
          summary.requested_count = requested_count;
          summary.completed_count = completed_items;
          summary.unique_decoded_count = committed_groups;

          {
            std::lock_guard<std::mutex> lock(mutex_);
            has_grabbed_ = status.ok() && !options.keyframe_only;
            batch_.clear_signal_locked();
          }

          if (on_finish) {
            on_finish(summary);
          }
        });
  }

  Expected<std::vector<std::string>> save_batch(
      const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
      std::string_view prefix, const GrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || encoders_.empty()) {
      return ErrorCode::not_ready;
    }
    if (batch_.running_locked() || output_dir.empty() || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    GrabOptions grab_opts = options.grab;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }
    const hal::ImageEncodeOptions enc_opts = detail::make_image_encode_options(
        options.format, options.jpeg_quality, options.webp_quality, options.webp_lossless,
        options.color);
    const std::string ext = detail::image_format_extension(options.format);
    std::vector<std::string> paths(timestamps.size());

    const Status batch_st = run_batch_pipeline_locked(
        timestamps, grab_opts,
        [&](const TimestampGroup& group, const GrabbedFrame& frame) -> Status {
          const hal::ImageInput input = detail::make_image_input(frame);
          for (const RequestSlot& slot : group.requests) {
            std::string file_path =
                detail::format_batch_image_path(output_dir, prefix, slot.request_index, ext);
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

  Status save_contact_sheet(std::string_view output_path, const ContactSheetOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || encoders_.empty()) {
      return ErrorCode::not_ready;
    }
    if (batch_.running_locked() || output_path.empty() || options.columns == 0 ||
        options.rows == 0) {
      return ErrorCode::invalid_argument;
    }

    Expected<std::vector<std::chrono::nanoseconds>> sample_ts =
        detail::resolve_contact_sheet_timestamps(options.timestamps, options.start, options.end,
                                                 content_.duration, options.columns, options.rows);
    if (!sample_ts) {
      return sample_ts.error();
    }

    const detail::ContactSheetSpec spec = detail::to_contact_sheet_spec(options);
    Expected<detail::ContactSheetCanvas> canvas = detail::ContactSheetCanvas::create(
        spec, content_.canvas_width, content_.canvas_height, sample_ts.value().size());
    if (!canvas) {
      return canvas.error();
    }

    GrabOptions cell_grab;
    cell_grab.width = canvas.value().cell_size().width;
    cell_grab.height = canvas.value().cell_size().height;
    cell_grab.fill_mode = options.fill_mode;
    cell_grab.keyframe_only = options.keyframe_only;

    const Status batch_st = run_batch_pipeline_locked(
        sample_ts.value(), cell_grab,
        [&](const TimestampGroup& group, const GrabbedFrame& frame) -> Status {
          canvas.value().blit_cells(group.requests, frame, group.effective_pts,
                                    options.draw_timecode);
          return {};
        });
    if (!batch_st.ok()) {
      return batch_st;
    }
    return canvas.value().save(encoders_, output_path, spec);
  }

 private:
  mutable std::mutex mutex_;
  bool active_ = false;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<EditorPipeline> graph_;
  EditorContent content_;
  GrabberConfig config_;
  std::vector<std::unique_ptr<hal::IImageEncoder>> encoders_;
  std::unique_ptr<SubtitleOverlayRenderer> subtitle_renderer_;
  std::unique_ptr<core::FrameBufferPool> black_pool_;
  CaptureCommitter committer_;
  core::EpochSource epochs_;
  std::uint64_t current_epoch_ = 1;
  core::TokenId next_token_id_ = 1;
  bool has_grabbed_ = false;
  detail::BatchWorkerController batch_;
};

YACutGrabber::YACutGrabber() : impl_(std::make_unique<Impl>()) {}
YACutGrabber::~YACutGrabber() = default;

bool YACutGrabber::active() const noexcept { return impl_->active(); }
bool YACutGrabber::batch_running() const noexcept { return impl_->batch_running(); }

Expected<GrabbedFrame> YACutGrabber::grab(std::chrono::nanoseconds pts,
                                          const GrabOptions& options) {
  return impl_->grab(pts, options);
}

Status YACutGrabber::save(std::chrono::nanoseconds pts, std::string_view output_path,
                          const GrabSaveOptions& options) {
  return impl_->save(pts, output_path, options);
}

Expected<std::vector<std::string>> YACutGrabber::save_batch(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
    std::string_view prefix, const GrabSaveOptions& options) {
  return impl_->save_batch(timestamps, output_dir, prefix, options);
}

Status YACutGrabber::grab_batch_async(const std::vector<std::chrono::nanoseconds>& timestamps,
                                      GrabBatchItemCallback on_item,
                                      GrabBatchFinishCallback on_finish,
                                      const GrabOptions& options) {
  return impl_->grab_batch_async(timestamps, std::move(on_item), std::move(on_finish),
                                 options);
}

Status YACutGrabber::cancel_batch() noexcept { return impl_->cancel_batch(); }

Status YACutGrabber::wait_batch() { return impl_->wait_batch(); }

Status YACutGrabber::save_contact_sheet(std::string_view output_path,
                                        const ContactSheetOptions& options) {
  return impl_->save_contact_sheet(output_path, options);
}

Status YACutGrabber::activate(std::shared_ptr<EditorRuntime> runtime,
                              std::shared_ptr<EditorPipeline> graph, EditorContent content,
                              GrabberConfig config, std::uint64_t epoch) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch);
}

void YACutGrabber::update_content(EditorContent content) {
  impl_->update_content(std::move(content));
}

Status YACutGrabber::deactivate() { return impl_->deactivate(); }

}  // namespace yacut::editor
