// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/grabber.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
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
#include "yacut/editor/player_graph.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

constexpr std::size_t kGrabBatchAdmissionCapacity = 4;

struct GrabBatchSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  bool cancel_requested = false;
  Status failure_status{};
};

core::Task<void> run_grab_video_token(std::shared_ptr<PlayerGraph> graph,
                                      std::shared_ptr<GrabBatchSignal> signal,
                                      core::VideoToken token,
                                      core::TokenAdmission::Slot slot) {
  const core::VideoResult result = co_await graph->video().execute(token);
  slot.release();
  // 在唤醒调用线程前释放 PlayerGraph，避免 ~PlayerGraph() 在工作线程晚于 ~EditorRuntime() 运行。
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

std::uint32_t align_even_min2(std::uint32_t value) noexcept {
  if (value <= 2U) {
    return 2U;
  }
  return value & ~1U;
}

std::uint32_t round_to_even_min2(double value) noexcept {
  if (!(value >= 2.0)) {
    return 2U;
  }
  const auto rounded = static_cast<std::uint64_t>(std::llround(value / 2.0)) * 2ULL;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(2ULL, rounded));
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

// 极简 5×7 点阵字模（0-9、':'、'.'），用于网格拼图左上角时间码，零字体库依赖。
const std::array<std::uint8_t, 7>* glyph_5x7(char ch) noexcept {
  static constexpr std::array<std::array<std::uint8_t, 7>, 12> kGlyphs = {{
      {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // 0
      {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
      {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F},  // 2
      {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E},  // 3
      {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // 4
      {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // 5
      {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // 6
      {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
      {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // 8
      {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // 9
      {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},  // :
      {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},  // .
  }};
  if (ch >= '0' && ch <= '9') return &kGlyphs[static_cast<std::size_t>(ch - '0')];
  if (ch == ':') return &kGlyphs[10];
  if (ch == '.') return &kGlyphs[11];
  return nullptr;
}

std::string format_short_timecode(std::chrono::nanoseconds ts) {
  const auto total_ms = std::max<std::int64_t>(
      0, std::chrono::duration_cast<std::chrono::milliseconds>(ts).count());
  const std::int64_t minutes = total_ms / 60'000;
  const std::int64_t seconds = (total_ms / 1'000) % 60;
  const std::int64_t tenths = (total_ms % 1'000) / 100;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02lld:%02lld.%lld", static_cast<long long>(minutes),
                static_cast<long long>(seconds), static_cast<long long>(tenths));
  return std::string(buf);
}

void draw_timecode_badge(std::uint8_t* canvas, std::uint32_t canvas_w, std::uint32_t canvas_h,
                         std::uint32_t origin_x, std::uint32_t origin_y, std::uint32_t max_w,
                         std::uint32_t max_h, std::string_view text) noexcept {
  constexpr std::uint32_t kScale = 2U;
  constexpr std::uint32_t kCharW = 6U * kScale;
  constexpr std::uint32_t kCharH = 7U * kScale;
  constexpr std::uint32_t kPad = 4U;

  const std::uint32_t box_w =
      std::min(max_w, static_cast<std::uint32_t>(text.size()) * kCharW + kPad * 2U);
  const std::uint32_t box_h = std::min(max_h, kCharH + kPad * 2U);
  // 半透明黑底条
  for (std::uint32_t y = 0; y < box_h && origin_y + y < canvas_h; ++y) {
    std::uint8_t* row =
        canvas + (static_cast<std::size_t>(origin_y + y) * canvas_w + origin_x) * 4U;
    for (std::uint32_t x = 0; x < box_w && origin_x + x < canvas_w; ++x) {
      std::uint8_t* px = row + x * 4U;
      px[0] = static_cast<std::uint8_t>((px[0] * 80U) / 255U);
      px[1] = static_cast<std::uint8_t>((px[1] * 80U) / 255U);
      px[2] = static_cast<std::uint8_t>((px[2] * 80U) / 255U);
      px[3] = 255U;
    }
  }
  // 白色点阵字符
  for (std::size_t idx = 0; idx < text.size(); ++idx) {
    const auto* bits = glyph_5x7(text[idx]);
    if (bits == nullptr) {
      continue;
    }
    const std::uint32_t gx = origin_x + kPad + static_cast<std::uint32_t>(idx) * kCharW;
    const std::uint32_t gy = origin_y + kPad;
    for (std::uint32_t r = 0; r < 7U; ++r) {
      const std::uint8_t row_bits = (*bits)[r];
      for (std::uint32_t c = 0; c < 5U; ++c) {
        if ((row_bits & (1U << (4U - c))) == 0U) {
          continue;
        }
        for (std::uint32_t sy = 0; sy < kScale; ++sy) {
          const std::uint32_t py = gy + r * kScale + sy;
          if (py >= canvas_h || py >= origin_y + box_h) continue;
          for (std::uint32_t sx = 0; sx < kScale; ++sx) {
            const std::uint32_t px_x = gx + c * kScale + sx;
            if (px_x >= canvas_w || px_x >= origin_x + box_w) continue;
            std::uint8_t* px =
                canvas + (static_cast<std::size_t>(py) * canvas_w + px_x) * 4U;
            px[0] = 255U;
            px[1] = 255U;
            px[2] = 255U;
            px[3] = 255U;
          }
        }
      }
    }
  }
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
    h = align_even ? round_to_even_min2(scaled)
                   : static_cast<std::uint32_t>(std::max<std::int64_t>(1, std::llround(scaled)));
  } else if (req_width == 0 && req_height > 0) {
    h = req_height;
    const double scaled = static_cast<double>(req_height) * static_cast<double>(canvas_width) /
                          static_cast<double>(canvas_height);
    w = align_even ? round_to_even_min2(scaled)
                   : static_cast<std::uint32_t>(std::max<std::int64_t>(1, std::llround(scaled)));
  } else {
    w = req_width;
    h = req_height;
  }
  if (align_even) {
    w = align_even_min2(w);
    h = align_even_min2(h);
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
    return batch_running_;
  }

  Status cancel_batch() noexcept {
    std::shared_ptr<GrabBatchSignal> sig;
    std::shared_ptr<PlayerGraph> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      sig = active_batch_signal_;
      graph = graph_;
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
    if (graph) {
      graph->abort_in_flight(/*permanent=*/false);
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

  Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<PlayerGraph> graph,
                  PlayerContent content, GrabberConfig config, std::uint64_t epoch) {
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
    current_epoch_ = epoch > 0 ? epoch : 1;
    epochs_.advance();
    next_token_id_ = 1;
    has_grabbed_ = false;
    active_ = true;
    return {};
  }

  void update_content(PlayerContent content) {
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
    static_cast<void>(cancel_batch());
    static_cast<void>(wait_batch());
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
      return {};
    }
    if (graph_) {
      graph_->video().detach_sink();
    }
    committer_.on_commit = nullptr;
    committer_.captured.reset();
    black_pool_.reset();
    encoders_.clear();
    graph_.reset();
    runtime_.reset();
    active_batch_signal_.reset();
    batch_running_ = false;
    has_grabbed_ = false;
    active_ = false;
    return {};
  }

  Expected<GrabbedFrame> grab_locked(std::chrono::nanoseconds pts, const GrabOptions& options) {
    if (!active_ || !graph_ || !runtime_) {
      return ErrorCode::not_ready;
    }
    if (batch_running_) {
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
    if (result.status == core::ExecStatus::failed) {
      return ErrorCode::decode_failed;
    }
    if (!committer_.captured.valid()) {
      return ErrorCode::decode_failed;
    }

    const auto* gpu_tex = committer_.captured.as<hal::GpuTexture>();
    if (gpu_tex == nullptr || gpu_tex->native_texture == nullptr || gpu_tex->width == 0 ||
        gpu_tex->height == 0) {
      committer_.captured.reset();
      return ErrorCode::decode_failed;
    }

    const std::uint32_t src_w = gpu_tex->width;
    const std::uint32_t src_h = gpu_tex->height;

    GrabbedFrame out;
    out.width = target_size.width;
    out.height = target_size.height;
    out.stride = target_size.width * 4U;
    out.format = hal::PixelFormat::bgra8;
    out.pts = pts;
    out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);

    hal::IGpuContext& gpu_ctx = graph_->renderer().context();
    if (src_w == target_size.width && src_h == target_size.height) {
      const hal::ReadbackTarget rb{out.pixels.data(), out.stride, src_w, src_h,
                                   hal::PixelFormat::bgra8};
      const Status rb_st = gpu_ctx.readback(committer_.captured, rb);
      committer_.captured.reset();
      if (!rb_st.ok()) {
        return rb_st.error();
      }
    } else {
      std::vector<std::uint8_t> src_bgra(static_cast<std::size_t>(src_w) * src_h * 4U);
      const hal::ReadbackTarget rb{src_bgra.data(), 0, src_w, src_h, hal::PixelFormat::bgra8};
      const Status rb_st = gpu_ctx.readback(committer_.captured, rb);
      committer_.captured.reset();
      if (!rb_st.ok()) {
        return rb_st.error();
      }
      detail::resample_bgra_frame(src_bgra.data(), src_w, src_h, out.pixels.data(),
                                  target_size.width, target_size.height, options.fill_mode);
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
    hal::ImageInput input;
    input.data = frame.value().pixels.data();
    input.width = frame.value().width;
    input.height = frame.value().height;
    input.stride = frame.value().stride;
    input.format = frame.value().format;

    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.color = options.color;
    return detail::encode_image_to_file(encoders_, input, output_path, enc_opts);
  }

  Status save(std::chrono::nanoseconds pts, std::string_view output_path,
              const GrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    return save_locked(pts, output_path, options);
  }

  struct RequestSlot {
    std::size_t request_index = 0;
    std::chrono::nanoseconds requested_pts{0};
  };

  struct TimestampGroup {
    std::chrono::nanoseconds effective_pts{0};
    std::vector<RequestSlot> requests;
  };

  // 对 pts 列表做容错钳位、升序排序与去重：
  // - 负值钳位到 0；超过 duration 时钳位到 duration - 1ns（落在有效半开区间 [0, duration) 尾帧）；
  // - 相同 effective_pts 归并为同一组，保留全部原始 (request_index, requested_pts)，
  //   保证外部返回数量与顺序和原始请求严格一致，且满足 ExportSink 严格递增契约。
  static std::vector<TimestampGroup> build_timestamp_groups(
      const std::vector<std::chrono::nanoseconds>& timestamps,
      std::chrono::nanoseconds duration) {
    std::vector<std::pair<std::chrono::nanoseconds, std::size_t>> entries;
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
      entries.emplace_back(clamped, i);
    }

    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
      if (a.first != b.first) {
        return a.first < b.first;
      }
      return a.second < b.second;
    });

    std::vector<TimestampGroup> groups;
    groups.reserve(entries.size());
    for (const auto& [clamped, idx] : entries) {
      if (!groups.empty() && groups.back().effective_pts == clamped) {
        groups.back().requests.push_back(RequestSlot{idx, timestamps[idx]});
      } else {
        TimestampGroup g;
        g.effective_pts = clamped;
        g.requests.push_back(RequestSlot{idx, timestamps[idx]});
        groups.push_back(std::move(g));
      }
    }
    return groups;
  }

  // 同 epoch 升序多槽流水批量抓帧核心（供同步 save_batch / save_contact_sheet 与异步 grab_batch_async 共用）：
  // - 仅在批次起点执行一次代次屏障，随后以 4 槽 TokenAdmission 连续派发同 epoch Token；
  // - ClipDecoder 内部依据 pts 与 KeyframeIndex 自动选择同 GOP 续解或跨 GOP 关键帧跳转；
  // - ExportSink 在 present Strand 上按 TokenId 保序回调 on_group_frame，实现解码/合成与回读/消费并行重叠。
  Status execute_batch_pipeline(
      const std::shared_ptr<EditorRuntime>& runtime, const std::shared_ptr<PlayerGraph>& graph,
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
      {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (signal->cancel_requested) {
          return ErrorCode::cancelled;
        }
      }
      if (token.context.id < first_token_id ||
          token.context.id >= first_token_id + groups.size()) {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (!signal->failed) {
          signal->failed = true;
          signal->failure_status = ErrorCode::decode_failed;
        }
        return ErrorCode::decode_failed;
      }
      const std::size_t gidx = static_cast<std::size_t>(token.context.id - first_token_id);
      const auto* gpu_tex = frame.as<hal::GpuTexture>();
      if (gpu_tex == nullptr || gpu_tex->native_texture == nullptr || gpu_tex->width == 0 ||
          gpu_tex->height == 0) {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (!signal->failed) {
          signal->failed = true;
          signal->failure_status = ErrorCode::decode_failed;
        }
        return ErrorCode::decode_failed;
      }

      const std::uint32_t src_w = gpu_tex->width;
      const std::uint32_t src_h = gpu_tex->height;

      GrabbedFrame out;
      out.width = target_size.width;
      out.height = target_size.height;
      out.stride = target_size.width * 4U;
      out.format = hal::PixelFormat::bgra8;
      out.pts = groups[gidx].effective_pts;
      out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);

      Status st{};
      if (src_w == target_size.width && src_h == target_size.height) {
        const hal::ReadbackTarget rb{out.pixels.data(), out.stride, src_w, src_h,
                                     hal::PixelFormat::bgra8};
        st = gpu_ctx.readback(frame, rb);
      } else {
        readback_scratch.resize(static_cast<std::size_t>(src_w) * src_h * 4U);
        const hal::ReadbackTarget rb{readback_scratch.data(), 0, src_w, src_h,
                                     hal::PixelFormat::bgra8};
        st = gpu_ctx.readback(frame, rb);
        if (st.ok()) {
          detail::resample_bgra_frame(readback_scratch.data(), src_w, src_h, out.pixels.data(),
                                      target_size.width, target_size.height, options.fill_mode);
        }
      }
      if (st.ok()) {
        st = on_group_frame(groups[gidx], std::move(out));
      }
      if (!st.ok()) {
        std::lock_guard<std::mutex> lock(signal->mutex);
        if (!signal->failed) {
          signal->failed = true;
          signal->failure_status = st;
        }
        return st;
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
          run_grab_video_token(graph, signal, std::move(token), std::move(acquired).value()));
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
    if (batch_running_) {
      return ErrorCode::invalid_argument;
    }
    if (timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    const GrabSize target_size = resolve_grab_size(
        options.width, options.height, content_.canvas_width, content_.canvas_height,
        options.align_even);
    if (target_size.width == 0 || target_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    const std::vector<TimestampGroup> groups =
        build_timestamp_groups(timestamps, content_.duration);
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

  Status grab_batch_async(std::vector<std::chrono::nanoseconds> timestamps,
                          GrabBatchItemCallback on_item, GrabBatchFinishCallback on_finish,
                          const GrabOptions& options) {
    std::thread prev_thread;
    std::shared_ptr<EditorRuntime> runtime;
    std::shared_ptr<PlayerGraph> graph;
    std::shared_ptr<GrabBatchSignal> signal;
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
      if (batch_running_) {
        return ErrorCode::invalid_argument;
      }
      if (timestamps.empty()) {
        return ErrorCode::invalid_argument;
      }
      target_size = resolve_grab_size(options.width, options.height, content_.canvas_width,
                                      content_.canvas_height, options.align_even);
      if (target_size.width == 0 || target_size.height == 0) {
        return ErrorCode::invalid_argument;
      }

      groups = build_timestamp_groups(timestamps, content_.duration);
      current_epoch_ = epochs_.advance();
      batch_epoch = current_epoch_;
      force_reposition = !has_grabbed_ || options.keyframe_only;
      first_token_id = next_token_id_;
      next_token_id_ += groups.size();

      runtime = runtime_;
      graph = graph_;
      signal = std::make_shared<GrabBatchSignal>();
      active_batch_signal_ = signal;
      batch_running_ = true;
      prev_thread = std::move(batch_thread_);
    }

    if (prev_thread.joinable()) {
      prev_thread.join();
    }

    std::thread worker([this, runtime = std::move(runtime), graph = std::move(graph),
                        signal = std::move(signal), groups = std::move(groups), target_size,
                        options, force_reposition, batch_epoch, first_token_id, requested_count,
                        on_item = std::move(on_item), on_finish = std::move(on_finish)]() mutable {
      std::size_t completed_items = 0;
      std::size_t committed_groups = 0;

      const Status status = execute_batch_pipeline(
          runtime, graph, groups, target_size, options, force_reposition, batch_epoch,
          first_token_id, signal, committed_groups,
          [&](const TimestampGroup& group, GrabbedFrame frame) -> Status {
            const std::size_t count = group.requests.size();
            for (std::size_t i = 0; i < count; ++i) {
              {
                std::lock_guard<std::mutex> lock(signal->mutex);
                if (signal->cancel_requested) {
                  return ErrorCode::cancelled;
                }
              }
              const RequestSlot& slot = group.requests[i];
              GrabBatchItem item;
              item.request_index = slot.request_index;
              item.requested_pts = slot.requested_pts;
              if (i + 1U == count) {
                item.frame = std::move(frame);
              } else {
                item.frame = frame;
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
        has_grabbed_ = status.ok() && !options.keyframe_only;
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

  Expected<std::vector<std::string>> save_batch(
      const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
      std::string_view prefix, const GrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || encoders_.empty()) {
      return ErrorCode::not_ready;
    }
    if (batch_running_ || output_dir.empty() || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    GrabOptions grab_opts = options.grab;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }
    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.color = options.color;

    const std::string ext = detail::image_format_extension(options.format);
    std::vector<std::string> paths(timestamps.size());

    const Status batch_st = run_batch_pipeline_locked(
        timestamps, grab_opts,
        [&](const TimestampGroup& group, GrabbedFrame frame) -> Status {
          hal::ImageInput input;
          input.data = frame.pixels.data();
          input.width = frame.width;
          input.height = frame.height;
          input.stride = frame.stride;
          input.format = frame.format;

          for (const RequestSlot& slot : group.requests) {
            char num_buf[32];
            std::snprintf(num_buf, sizeof(num_buf), "%04zu", slot.request_index);
            std::string file_path(output_dir);
            if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
              file_path.push_back('/');
            }
            file_path += prefix;
            file_path += num_buf;
            file_path += ext;

            if (const Status st = detail::encode_image_to_file(encoders_, input, file_path,
                                                               enc_opts);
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
    if (batch_running_ || output_path.empty() || options.columns == 0 || options.rows == 0) {
      return ErrorCode::invalid_argument;
    }

    std::vector<std::chrono::nanoseconds> sample_ts = options.timestamps;
    if (sample_ts.empty()) {
      const std::chrono::nanoseconds range_start =
          std::max(std::chrono::nanoseconds::zero(), options.start);
      const std::chrono::nanoseconds range_end =
          options.end > std::chrono::nanoseconds::zero()
              ? std::min(options.end, content_.duration)
              : content_.duration;
      if (range_end <= range_start) {
        return ErrorCode::invalid_argument;
      }
      const std::size_t total_cells =
          static_cast<std::size_t>(options.columns) * static_cast<std::size_t>(options.rows);
      // 末格回退 1ms，避免落在半开区间 [start, end) 之外取到黑帧。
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

    const GrabSize cell_size =
        resolve_grab_size(options.cell_width, options.cell_height, content_.canvas_width,
                          content_.canvas_height, /*align_even=*/false);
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
    // 深灰底色区分每格边框（BGRA: 24, 24, 24, 255）
    auto* words = reinterpret_cast<std::uint32_t*>(canvas.data());
    std::fill_n(words, static_cast<std::size_t>(sheet_w) * sheet_h, 0xFF181818U);

    GrabOptions cell_grab;
    cell_grab.width = cell_size.width;
    cell_grab.height = cell_size.height;
    cell_grab.fill_mode = options.fill_mode;
    cell_grab.keyframe_only = options.keyframe_only;

    const Status batch_st = run_batch_pipeline_locked(
        sample_ts, cell_grab,
        [&](const TimestampGroup& group, GrabbedFrame frame) -> Status {
          for (const RequestSlot& slot : group.requests) {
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
              draw_timecode_badge(canvas.data(), sheet_w, sheet_h, dst_x + 4U, dst_y + 4U,
                                  cell_size.width > 8U ? cell_size.width - 8U : cell_size.width,
                                  cell_size.height > 8U ? cell_size.height - 8U : cell_size.height,
                                  format_short_timecode(group.effective_pts));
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
    return detail::encode_image_to_file(encoders_, input, output_path, enc_opts);
  }

 private:
  mutable std::mutex mutex_;
  bool active_ = false;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<PlayerGraph> graph_;
  PlayerContent content_;
  GrabberConfig config_;
  std::vector<std::unique_ptr<hal::IImageEncoder>> encoders_;
  std::unique_ptr<core::FrameBufferPool> black_pool_;
  CaptureCommitter committer_;
  core::EpochSource epochs_;
  std::uint64_t current_epoch_ = 1;
  core::TokenId next_token_id_ = 1;
  bool has_grabbed_ = false;
  bool batch_running_ = false;
  std::shared_ptr<GrabBatchSignal> active_batch_signal_;
  std::thread batch_thread_;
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

Status YACutGrabber::grab_batch_async(std::vector<std::chrono::nanoseconds> timestamps,
                                          GrabBatchItemCallback on_item,
                                          GrabBatchFinishCallback on_finish,
                                          const GrabOptions& options) {
  return impl_->grab_batch_async(std::move(timestamps), std::move(on_item), std::move(on_finish),
                                 options);
}

Status YACutGrabber::cancel_batch() noexcept { return impl_->cancel_batch(); }

Status YACutGrabber::wait_batch() { return impl_->wait_batch(); }

Status YACutGrabber::save_contact_sheet(std::string_view output_path,
                                            const ContactSheetOptions& options) {
  return impl_->save_contact_sheet(output_path, options);
}

Status YACutGrabber::activate(std::shared_ptr<EditorRuntime> runtime,
                                  std::shared_ptr<PlayerGraph> graph, PlayerContent content,
                                  GrabberConfig config, std::uint64_t epoch) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch);
}

void YACutGrabber::update_content(PlayerContent content) {
  impl_->update_content(std::move(content));
}

Status YACutGrabber::deactivate() { return impl_->deactivate(); }

}  // namespace yacut::editor
