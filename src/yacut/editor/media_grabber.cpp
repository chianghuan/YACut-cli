// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/media_grabber.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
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
#include "yacut/editor/grab_common.hpp"
#include "yacut/editor/media_grabber_planner.hpp"
#include "yacut/editor/ops/ops.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;
using detail::GrabBatchSignal;
using detail::GrabRequestSlot;
using detail::MediaBatchGroup;
using detail::ResolvedGrabTarget;

constexpr std::size_t kMediaGrabBatchAdmissionCapacity = 4;
constexpr core::TrackId kSingleTrackId = 1;
constexpr core::ClipId kSingleClipId = 1;
constexpr core::AssetId kSingleAssetId = 1;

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
  req.asset_id = kSingleAssetId;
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
  op.asset_id = kSingleAssetId;
  op.layer = 0;
  op.source_ts = source_ts;
  op.source_in = std::chrono::nanoseconds::zero();
  op.source_out = duration > std::chrono::nanoseconds::zero() ? duration
                                                              : std::chrono::nanoseconds::max();
  op.speed = 1.0;
  op.reversed = false;
  return op;
}

detail::ContactSheetSpec to_contact_sheet_spec(const MediaContactSheetOptions& options) noexcept {
  detail::ContactSheetSpec spec;
  spec.columns = options.columns;
  spec.rows = options.rows;
  spec.cell_width = options.cell_width;
  spec.cell_height = options.cell_height;
  spec.padding = options.padding;
  spec.draw_timecode = options.draw_timecode;
  spec.format = options.format;
  spec.jpeg_quality = options.jpeg_quality;
  spec.webp_quality = options.webp_quality;
  spec.webp_lossless = options.webp_lossless;
  return spec;
}

}  // namespace

class MediaGrabber::Impl {
 public:
  Impl(std::string_view media_path, MediaGrabberConfig config) {
    open_status_ = open_internal(media_path, std::move(config));
    if (!open_status_.ok()) {
      take_resources_locked().release();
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
    if (closed_ || !open_status_.ok() || !session_) {
      return {};
    }
    return detail::filter_keyframe_timestamps(session_->video_keyframes(), filter);
  }

  Status cancel_batch() noexcept {
    std::shared_ptr<GrabBatchSignal> sig;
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
      std::unique_lock<std::mutex> lock(mutex_);
      // on_finish 在批处理线程上执行；在回调内等待自身会 join 当前线程。
      if (batch_thread_id_ == std::this_thread::get_id()) {
        return ErrorCode::invalid_argument;
      }
      // 覆盖 grab_batch_async() 在锁外构造 worker 的窗口：发布完成前不返回。
      batch_cv_.wait(lock, [this] { return !batch_starting_; });
      if (batch_thread_.joinable()) {
        to_join = std::move(batch_thread_);
      } else if (batch_running_) {
        // 另一个 wait_batch() 已经取走线程对象；等这批真正结束再返回。
        batch_cv_.wait(lock, [this] { return !batch_running_; });
      }
    }
    if (to_join.joinable()) {
      to_join.join();
    }
    return {};
  }

  void close() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      // 不能在批处理回调线程上销毁/关闭自身；交给调用方在回调外重试。
      if (batch_thread_id_ == std::this_thread::get_id()) {
        return;
      }
    }
    static_cast<void>(cancel_batch());
    static_cast<void>(wait_batch());
    OwnedResources resources;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) {
        return;
      }
      closed_ = true;
      active_batch_signal_.reset();
      batch_running_ = false;
      has_grabbed_ = false;
      resources = take_resources_locked();
    }
    resources.release();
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
    const hal::ImageEncodeOptions enc_opts = detail::make_image_encode_options(
        options.format, options.jpeg_quality, options.webp_quality, options.webp_lossless,
        options.color);
    return detail::encode_image_to_file(encoders_, detail::make_image_input(frame.value()),
                                        output_path, enc_opts);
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
    const hal::ImageEncodeOptions enc_opts = detail::make_image_encode_options(
        options.format, options.jpeg_quality, options.webp_quality, options.webp_lossless,
        options.color);
    const std::string ext = detail::image_format_extension(options.format);
    std::vector<std::string> paths(timestamps.size());

    const Status batch_st = run_batch_pipeline_locked(
        timestamps, grab_opts,
        [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
          const hal::ImageInput input = detail::make_image_input(frame);
          for (const GrabRequestSlot& slot : group.requests) {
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

  Status grab_batch_async(std::vector<std::chrono::nanoseconds> timestamps,
                          GrabBatchItemCallback on_item, GrabBatchFinishCallback on_finish,
                          const MediaGrabOptions& options) {
    std::thread prev_thread;
    std::promise<void> start_promise;
    std::shared_future<void> start_future = start_promise.get_future().share();
    std::shared_ptr<RealClipDecodeSession> session;
    std::shared_ptr<hal::IRenderer> gpu_renderer;
    std::shared_ptr<GrabBatchSignal> signal;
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
      if (batch_running_ || batch_starting_ || timestamps.empty()) {
        return ErrorCode::invalid_argument;
      }
      // on_finish 在批处理线程上执行；禁止在回调内再次启动批次，否则会自我 join。
      if (batch_thread_id_ == std::this_thread::get_id()) {
        return ErrorCode::invalid_argument;
      }
      target_size = resolve_grab_size(options.width, options.height, display_width_,
                                      display_height_, options.align_even);
      if (target_size.width == 0 || target_size.height == 0) {
        return ErrorCode::invalid_argument;
      }

      const GrabTolerance eff_tol = detail::sanitize_tolerance(options.tolerance);
      groups = detail::build_media_batch_groups(timestamps, duration_, eff_tol,
                                                session_->video_keyframes());
      current_epoch_ = epochs_.advance();
      batch_epoch = current_epoch_;
      force_reposition = !has_grabbed_ || groups.front().target.keyframe_only;
      first_token_id = next_token_id_;
      next_token_id_ += groups.size();

      session = session_;
      gpu_renderer = gpu_renderer_;
      signal = std::make_shared<GrabBatchSignal>();
      active_batch_signal_ = signal;
      batch_starting_ = true;
      batch_running_ = true;
      prev_thread = std::move(batch_thread_);
    }

    if (prev_thread.joinable()) {
      prev_thread.join();
    }

    const bool last_was_keyframe = groups.back().target.keyframe_only;
    std::thread worker;
    try {
      worker = std::thread([this, start_future = std::move(start_future),
                            session = std::move(session), gpu_renderer = std::move(gpu_renderer),
                            signal = std::move(signal), groups = std::move(groups), target_size,
                            options, force_reposition, batch_epoch, first_token_id, requested_count,
                            last_was_keyframe, on_item = std::move(on_item),
                            on_finish = std::move(on_finish)]() mutable {
        // 等 batch_thread_ / batch_thread_id_ 发布完成后再触碰 this，消除线程发布锁间隙。
        start_future.wait();
        std::size_t completed_items = 0;
        std::size_t committed_groups = 0;

        const Status status = execute_batch_pipeline(
            session, gpu_renderer, groups, target_size, options, force_reposition, batch_epoch,
            first_token_id, signal, committed_groups,
            [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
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
          has_grabbed_ = status.ok() && !last_was_keyframe;
          active_batch_signal_.reset();
        }

        if (on_finish) {
          on_finish(summary);
        }

        {
          std::lock_guard<std::mutex> lock(mutex_);
          batch_thread_id_ = {};
          batch_running_ = false;
          batch_cv_.notify_all();
        }
      });
    } catch (...) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        batch_starting_ = false;
        batch_running_ = false;
        active_batch_signal_.reset();
        batch_cv_.notify_all();
      }
      return ErrorCode::backend_creation_failed;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      batch_thread_ = std::move(worker);
      batch_thread_id_ = batch_thread_.get_id();
      batch_starting_ = false;
      batch_cv_.notify_all();
    }
    start_promise.set_value();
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

    Expected<std::vector<std::chrono::nanoseconds>> sample_ts =
        detail::resolve_contact_sheet_timestamps(options.timestamps, options.start, options.end,
                                                 duration_, options.columns, options.rows);
    if (!sample_ts) {
      return sample_ts.error();
    }

    const detail::ContactSheetSpec spec = to_contact_sheet_spec(options);
    Expected<detail::ContactSheetCanvas> canvas = detail::ContactSheetCanvas::create(
        spec, display_width_, display_height_, sample_ts.value().size());
    if (!canvas) {
      return canvas.error();
    }

    const GrabTolerance eff_tol = detail::sanitize_tolerance(options.tolerance);
    MediaGrabOptions cell_grab;
    cell_grab.width = canvas.value().cell_size().width;
    cell_grab.height = canvas.value().cell_size().height;
    cell_grab.fill_mode = options.fill_mode;
    cell_grab.tolerance = eff_tol;

    const Status batch_st = run_batch_pipeline_locked(
        sample_ts.value(), cell_grab,
        [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
          const std::chrono::nanoseconds badge_pts =
              eff_tol.is_exact() ? group.effective_pts : frame.actual_pts;
          canvas.value().blit_cells(group.requests, frame, badge_pts, options.draw_timecode);
          return {};
        });
    if (!batch_st.ok()) {
      return batch_st;
    }
    return canvas.value().save(encoders_, output_path, spec);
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

    const std::vector<std::chrono::nanoseconds> kf_pts =
        detail::filter_keyframe_timestamps(session_->video_keyframes(), filter);
    if (kf_pts.empty()) {
      return std::vector<MediaKeyframeInfo>{};
    }

    MediaGrabOptions grab_opts = options.grab;
    grab_opts.tolerance = GrabTolerance::keyframe_before();
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }

    const hal::ImageEncodeOptions enc_opts = detail::make_image_encode_options(
        options.format, options.jpeg_quality, options.webp_quality, options.webp_lossless,
        options.color);
    const std::string ext = detail::image_format_extension(options.format);
    std::vector<MediaKeyframeInfo> results(kf_pts.size());

    const Status batch_st = run_batch_pipeline_locked(
        kf_pts, grab_opts,
        [&](const MediaBatchGroup& group, GrabbedFrame frame) -> Status {
          const hal::ImageInput input = detail::make_image_input(frame);
          for (const GrabRequestSlot& slot : group.requests) {
            std::string file_path =
                detail::format_batch_image_path(output_dir, prefix, slot.request_index, ext);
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
  struct OwnedResources {
    std::shared_ptr<RealClipDecodeSession> session;
    std::shared_ptr<hal::IRenderer> gpu_renderer;
    std::vector<std::unique_ptr<hal::IImageEncoder>> encoders;
    std::unique_ptr<core::SerialExecutor> sink_exec;
    std::unique_ptr<core::SerialExecutor> decode_exec;
    std::unique_ptr<core::SerialExecutor> io_exec;
    std::unique_ptr<core::ThreadPoolExecutor> pool;

    void release() noexcept {
      // 严格按依赖逆序释放：先关闭解码会话（需借助 io_exec 排空），再销毁渲染器与执行器。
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
  };

  OwnedResources take_resources_locked() noexcept {
    OwnedResources res;
    res.session = std::move(session_);
    res.gpu_renderer = std::move(gpu_renderer_);
    res.encoders = std::move(encoders_);
    res.sink_exec = std::move(sink_exec_);
    res.decode_exec = std::move(decode_exec_);
    res.io_exec = std::move(io_exec_);
    res.pool = std::move(pool_);
    return res;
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
      if (color_renderer != nullptr && pkt.layout != hal::PixelFormat::unknown &&
          color_renderer->supports_input(pkt.layout)) {
        co_await core::schedule_on(gpu_renderer->context().executor());
        if (token.cancelled()) {
          co_return ErrorCode::cancelled;
        }
        hal::ExternalTexture ext;
        ext.native_handle = pkt.raw_frame.payload();
        ext.kind = pkt.kind;
        ext.format = pkt.layout;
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
    out.expect_pts = expect_pts;
    out.actual_pts = actual_pts;

    if (gpu_converted.valid()) {
      const Status rb_st = detail::readback_or_copy_bgra_frame(
          gpu_renderer->context(), gpu_converted, dims.width, dims.height, target_size,
          options.fill_mode, out, readback_scratch);
      if (!rb_st.ok()) {
        co_return rb_st.error();
      }
      co_return out;
    }

    // 纯 CPU SIMD / 标量路径（默认）：与 ColorNormalizeOp 共享同一套色彩/SAR/旋转 SSOT。
    if (pkt.kind != hal::TextureKind::cpu_buffer) {
      co_return ErrorCode::decode_failed;
    }

    out.width = target_size.width;
    out.height = target_size.height;
    out.stride = target_size.width * 4U;
    out.format = hal::PixelFormat::bgra8;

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
                                        std::shared_ptr<GrabBatchSignal> signal,
                                        const BatchTokenContext* ctx, std::size_t gidx,
                                        core::VideoToken token,
                                        core::TokenAdmission::Slot slot) {
    struct CompletionGuard {
      std::shared_ptr<GrabBatchSignal> sig;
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

    auto record_failure = [&](Status err) {
      std::lock_guard<std::mutex> lock(signal->mutex);
      if (!signal->failed) {
        signal->failed = true;
        signal->failure_status = err;
      }
    };

    const MediaBatchGroup& group = (*ctx->groups)[gidx];
    const core::ClipDecodeOp op = make_decode_op(group.target.decode_pts, ctx->duration);
    const core::VideoResult decoded = co_await session->decode(op, token, /*metrics=*/nullptr);
    if (decoded.status == core::ExecStatus::cancelled) {
      record_failure(ErrorCode::cancelled);
      co_return;
    }
    if (decoded.status != core::ExecStatus::ok || !decoded.frame.valid()) {
      record_failure(ErrorCode::decode_failed);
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
      record_failure(frame.error());
      co_return;
    }

    const Status cb_st = (*ctx->on_group_frame)(group, std::move(frame.value()));
    if (!cb_st.ok()) {
      record_failure(cb_st);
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
    if (batch_running_ || pts < std::chrono::nanoseconds::zero()) {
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

    const GrabTolerance eff_tol = detail::sanitize_tolerance(options.tolerance);

    // 第 0 层（已解缓存直接命中）：仅对有限容差窗口启用（keyframe_before / nearest_keyframe
    // 明确要求落到关键帧，不复用先前缓存的任意非关键帧）。若重排窗口边界帧已落在容差闭区间内，
    // 复用当前代次免 seek / 免 flush / 零解码直接命中 ClipDecoder 缓存。
    const bool finite_tolerance =
        !eff_tol.is_exact() && eff_tol.before < std::chrono::nanoseconds::max() &&
        eff_tol.after < std::chrono::nanoseconds::max();
    bool cache_window_hit = false;
    ResolvedGrabTarget resolved{};
    if (finite_tolerance && has_grabbed_) {
      const std::chrono::nanoseconds lo = detail::sat_sub_ns(effective_pts, eff_tol.before);
      const std::chrono::nanoseconds hi = detail::sat_add_ns(effective_pts, eff_tol.after);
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
      resolved = detail::resolve_grab_target(effective_pts, eff_tol, session_->video_keyframes(),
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
      core::TokenId first_token_id, const std::shared_ptr<GrabBatchSignal>& signal,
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

    const GrabTolerance eff_tol = detail::sanitize_tolerance(options.tolerance);
    const std::vector<MediaBatchGroup> groups = detail::build_media_batch_groups(
        timestamps, duration_, eff_tol, session_->video_keyframes());
    current_epoch_ = epochs_.advance();
    const bool force_reposition = !has_grabbed_ || groups.front().target.keyframe_only;
    const core::TokenId first_token_id = next_token_id_;
    next_token_id_ += groups.size();

    auto signal = std::make_shared<GrabBatchSignal>();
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
  bool batch_starting_ = false;
  std::shared_ptr<GrabBatchSignal> active_batch_signal_;
  std::thread batch_thread_;
  std::thread::id batch_thread_id_{};
  std::condition_variable batch_cv_;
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
