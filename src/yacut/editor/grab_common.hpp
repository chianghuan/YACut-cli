// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// YACutGrabber 与 MediaGrabber 共用的内部批量控制、GPU 回读/重采样、文件编码与网格拼图助手。

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/hal/image_encoder.hpp"
#include "yacut/hal/renderer.hpp"

namespace yacut::editor::detail {

struct GrabBatchSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  bool cancel_requested = false;
  core::Status failure_status{};
};

// 异步批抓工作线程控制器（由宿主 mutex 保护）：
// 统一封装线程发布门闩（start_promise/start_future 消除锁间隙）、取消信号持有、
// 自 join 检测（回调线程内调用 wait/start/deactivate 返回 invalid_argument）与同步等待。
class BatchWorkerController final {
 public:
  struct LaunchTicket {
    std::thread prev_thread;
    std::shared_ptr<GrabBatchSignal> signal;
  };

  BatchWorkerController() = default;
  ~BatchWorkerController() = default;

  BatchWorkerController(const BatchWorkerController&) = delete;
  BatchWorkerController& operator=(const BatchWorkerController&) = delete;
  BatchWorkerController(BatchWorkerController&&) = delete;
  BatchWorkerController& operator=(BatchWorkerController&&) = delete;

  bool running_locked() const noexcept { return running_; }
  bool busy_locked() const noexcept { return running_ || starting_; }
  bool on_worker_thread_locked() const noexcept {
    return thread_id_ == std::this_thread::get_id();
  }
  std::shared_ptr<GrabBatchSignal> active_signal_locked() const noexcept { return active_signal_; }
  void clear_signal_locked() noexcept { active_signal_.reset(); }
  void reset_idle_locked() noexcept {
    active_signal_.reset();
    running_ = false;
  }

  static void request_cancel_signal(const std::shared_ptr<GrabBatchSignal>& sig) noexcept {
    if (!sig) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(sig->mutex);
      sig->cancel_requested = true;
    }
    sig->cv.notify_all();
  }

  // 调用方需持有宿主 mutex；返回旧线程句柄与新批次信号，随后在锁外调用 launch()。
  LaunchTicket begin_launch_locked() {
    LaunchTicket ticket;
    ticket.signal = std::make_shared<GrabBatchSignal>();
    active_signal_ = ticket.signal;
    starting_ = true;
    running_ = true;
    ticket.prev_thread = std::move(thread_);
    return ticket;
  }

  // 在锁外回收旧线程并启动新工作线程；worker 在 thread_ / thread_id_ 发布完成后才执行 worker_fn。
  template <typename WorkerFn>
  core::Status launch(std::mutex& mutex, LaunchTicket ticket, WorkerFn&& worker_fn) {
    if (ticket.prev_thread.joinable()) {
      ticket.prev_thread.join();
    }

    std::optional<std::promise<void>> start_promise;
    std::thread worker;
    try {
      start_promise.emplace();
      std::shared_future<void> start_future = start_promise->get_future().share();
      worker = std::thread([this, &mutex, start_future = std::move(start_future),
                            fn = std::forward<WorkerFn>(worker_fn)]() mutable {
        // 等 thread_ / thread_id_ 发布完成后再触碰宿主状态，消除线程发布锁间隙。
        start_future.wait();
        fn();
        {
          std::lock_guard<std::mutex> lock(mutex);
          thread_id_ = {};
          running_ = false;
          cv_.notify_all();
        }
      });
    } catch (...) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        starting_ = false;
        running_ = false;
        active_signal_.reset();
        cv_.notify_all();
      }
      return core::ErrorCode::backend_creation_failed;
    }

    {
      std::lock_guard<std::mutex> lock(mutex);
      thread_ = std::move(worker);
      thread_id_ = thread_.get_id();
      starting_ = false;
      cv_.notify_all();
    }
    start_promise->set_value();
    return {};
  }

  core::Status wait(std::mutex& mutex) {
    std::thread to_join;
    {
      std::unique_lock<std::mutex> lock(mutex);
      // 回调在批处理线程上执行；在 on_finish 内等待自身会 join 当前线程。
      // 这是一种可检测的误用，直接返回错误而不是 std::terminate()。
      if (thread_id_ == std::this_thread::get_id()) {
        return core::ErrorCode::invalid_argument;
      }
      // 覆盖 grab_batch_async() 在锁外构造 worker 的窗口：发布完成前不返回。
      cv_.wait(lock, [this] { return !starting_; });
      if (thread_.joinable()) {
        to_join = std::move(thread_);
      } else if (running_) {
        // 另一个 wait_batch() 已经取走线程对象；等这批真正结束再返回。
        cv_.wait(lock, [this] { return !running_; });
      }
    }
    if (to_join.joinable()) {
      to_join.join();
    }
    return {};
  }

 private:
  bool running_ = false;
  bool starting_ = false;
  std::shared_ptr<GrabBatchSignal> active_signal_;
  std::thread thread_;
  std::thread::id thread_id_{};
  std::condition_variable cv_;
};

// 生成批量导出图片路径：<output_dir>/<prefix><04zu><ext>。
std::string format_batch_image_path(std::string_view output_dir, std::string_view prefix,
                                    std::size_t index, std::string_view ext);

hal::ImageEncodeOptions make_image_encode_options(
    hal::ImageEncodeFormat format, int jpeg_quality, int webp_quality, bool webp_lossless,
    std::optional<hal::ColorInfo> color = std::nullopt) noexcept;

hal::ImageInput make_image_input(const GrabbedFrame& frame) noexcept;

// 从 GPU 纹理（或 CPU 纹理）回读为紧密 BGRA8，并在尺寸不同时一步重采样至 target_size。
core::Status readback_or_copy_bgra_frame(
    hal::IGpuContext& gpu_ctx, const core::FrameRef& frame, std::uint32_t src_w,
    std::uint32_t src_h, GrabSize target_size, core::FillMode fill_mode, GrabbedFrame& out,
    std::vector<std::uint8_t>& readback_scratch,
    std::shared_ptr<const core::BakedColorLut3D> color_lut = nullptr);

// 将同一去重时间戳组的解码结果分发给该组全部原始请求下标（最后一个槽位移动避免多余拷贝）。
core::Status dispatch_batch_group_items(const std::vector<GrabRequestSlot>& requests,
                                        GrabbedFrame frame, GrabBatchSignal& signal,
                                        const GrabBatchItemCallback& on_item,
                                        std::size_t& completed_items);

// 解析网格拼图采样时间戳列表：非空时原样返回，否则按 [start, end) 均匀采样 columns * rows 帧。
core::Expected<std::vector<std::chrono::nanoseconds>> resolve_contact_sheet_timestamps(
    const std::vector<std::chrono::nanoseconds>& requested, std::chrono::nanoseconds start,
    std::chrono::nanoseconds end, std::chrono::nanoseconds duration, std::uint32_t columns,
    std::uint32_t rows);

struct ContactSheetSpec {
  std::uint32_t columns = 4;
  std::uint32_t rows = 4;
  std::uint32_t cell_width = 320;
  std::uint32_t cell_height = 0;
  std::uint32_t padding = 4;
  bool draw_timecode = true;
  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::jpeg;
  int jpeg_quality = 88;
  int webp_quality = 85;
  bool webp_lossless = false;
};

template <typename OptionsT>
inline ContactSheetSpec to_contact_sheet_spec(const OptionsT& options) noexcept {
  ContactSheetSpec spec;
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

// 网格拼图画布：封装网格尺寸计算、深灰底初始化、单格贴图/时间码绘制与原子编码落盘。
class ContactSheetCanvas {
 public:
  static core::Expected<ContactSheetCanvas> create(const ContactSheetSpec& spec,
                                                   std::uint32_t source_width,
                                                   std::uint32_t source_height,
                                                   std::size_t item_count);

  GrabSize cell_size() const noexcept { return cell_size_; }

  void blit_cells(const std::vector<GrabRequestSlot>& requests, const GrabbedFrame& frame,
                  std::chrono::nanoseconds badge_pts, bool draw_timecode) noexcept;

  core::Status save(const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
                    std::string_view output_path, const ContactSheetSpec& spec) const;

 private:
  GrabSize cell_size_{};
  std::uint32_t cols_ = 0;
  std::uint32_t pad_ = 0;
  std::uint32_t sheet_w_ = 0;
  std::uint32_t sheet_h_ = 0;
  std::vector<std::uint8_t> pixels_;
};

}  // namespace yacut::editor::detail
