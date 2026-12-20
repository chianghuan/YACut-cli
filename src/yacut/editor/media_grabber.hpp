// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 轻量单视频抽帧器（MediaGrabber）：
//
// - 面向“单个视频文件快速抽帧 / 缩略图 / 网格拼图 / 关键帧导出”的独立门面，无需构造草稿 JSON、
//   YACutEditor、EditorRuntime、EditorPipeline、CompositorOp 或音频管线；
// - 直接复用底层最小子集：MediaStreamReader + ClipDemuxer + ClipDecoder（RealClipDecodeSession）
//   + ColorNormalize SSOT（默认纯 CPU SIMD，可选 GPU IColorConvertRenderer）+ 图片编码器链；
// - 支持单视频专属的时间容差 GrabTolerance（exact / within / keyframe_before / nearest_keyframe）：
//   单视频内任意落入容差窗口的解码帧均为该视频真实存在的一帧（并通过 GrabbedFrame::expect_pts 与
//   actual_pts 如实回报）；多轨草稿 YACutGrabber 不启用容差，避免各轨漂移拼出不存在的错位合成帧；
// - 支持批量同 epoch 多槽流水（越界容错钳位、排序去重与关键帧归并）、异步批量抓帧与时间码网格拼图。
//
// 典型用法：
//   yacut::editor::MediaGrabber grabber("video.mp4");
//   if (grabber.valid()) {
//     auto frame = grabber.grab(std::chrono::seconds(1));
//     grabber.save(std::chrono::seconds(2), "out.png");
//   }

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/hal/image_encoder.hpp"
#include "yacut/hal/media_info.hpp"

namespace yacut::editor {

// 单视频抓帧时间容差窗口：[target - before, target + after] 闭区间内的解码帧均视为有效。
// - exact()：精确解码目标时刻（默认）；
// - within(r)：对称容差半径 [target - r, target + r]；
// - keyframe_before()：允许向前容忍至最近关键帧（不跨过目标）；
// - nearest_keyframe()：允许前后容忍至距离最近的关键帧。
struct GrabTolerance {
  std::chrono::nanoseconds before{0};
  std::chrono::nanoseconds after{0};

  static constexpr GrabTolerance exact() noexcept { return {}; }

  static constexpr GrabTolerance within(std::chrono::nanoseconds radius) noexcept {
    const auto clamped =
        radius < std::chrono::nanoseconds::zero() ? std::chrono::nanoseconds::zero() : radius;
    return GrabTolerance{clamped, clamped};
  }

  static constexpr GrabTolerance keyframe_before() noexcept {
    return GrabTolerance{std::chrono::nanoseconds::max(), std::chrono::nanoseconds::zero()};
  }

  static constexpr GrabTolerance nearest_keyframe() noexcept {
    return GrabTolerance{std::chrono::nanoseconds::max(), std::chrono::nanoseconds::max()};
  }

  constexpr bool is_exact() const noexcept {
    return before <= std::chrono::nanoseconds::zero() &&
           after <= std::chrono::nanoseconds::zero();
  }

  constexpr bool operator==(const GrabTolerance&) const noexcept = default;
};

struct MediaGrabOptions {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  bool align_even = false;
  // 时间容差窗口（默认 exact）：支持缓存命中、前后关键帧短路、提前停解与批量归并。
  GrabTolerance tolerance = GrabTolerance::exact();
};

struct MediaGrabSaveOptions {
  MediaGrabOptions grab{};
  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::png;
  int jpeg_quality = 90;
  int webp_quality = 85;
  bool webp_lossless = false;
  hal::ColorInfo color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                       hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                       hal::BitDepth::bit8};
};

struct MediaContactSheetOptions {
  // 若非空则按指定时间戳抽帧；为空则按 [start, end) 均匀采样 columns * rows 帧。
  std::vector<std::chrono::nanoseconds> timestamps;
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds end{0};  // <= 0 表示素材总时长
  std::uint32_t columns = 4;
  std::uint32_t rows = 4;
  std::uint32_t cell_width = 320;
  std::uint32_t cell_height = 0;  // 0 表示按显示宽高比推导
  std::uint32_t padding = 4;
  bool draw_timecode = true;
  GrabTolerance tolerance = GrabTolerance::exact();
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::jpeg;
  int jpeg_quality = 88;
  int webp_quality = 85;
  bool webp_lossless = false;
};

struct MediaGrabberConfig {
  // 可选外部后端注册表：按需拷贝其中已注册的硬解 / GPU 渲染器 / 平台图片编码器。
  const core::BackendRegistry* backends = nullptr;
  // 默认 false：纯 CPU SIMD 色彩与朝向归一化，跳过 GPU 上下文初始化与 readback；
  // 设为 true 时优先使用 backends 中支持色彩转换的 GPU 渲染器。
  bool prefer_gpu = false;
  // 可选：显式指定渲染器后端名（非空或 prefer_gpu == true 时尝试创建）。
  std::string preferred_renderer;
  // 可选：优先使用的图片编码后端名（空串时按 BackendRegistry -> FFmpeg 软编兜底）。
  std::string preferred_image_encoder;
  // 内部轻量线程池线程数（默认 2：支持 IO/解码 与 归一化/缩放/编码 双段重叠流水）。
  std::size_t worker_threads = 2;
};

struct KeyframeFilterOptions {
  // 扫描时间区间；end <= 0 表示至素材结尾。
  std::chrono::nanoseconds start{0};
  std::chrono::nanoseconds end{0};
  // 相邻关键帧最小时间间隔（防止 All-Intra / ProRes 素材输出过多）。
  std::chrono::nanoseconds min_interval{std::chrono::milliseconds(500)};
  // 最多返回/导出帧数上限（0 表示不限）。
  std::size_t max_frames = 64;
};

struct MediaKeyframeInfo {
  std::string path;
  std::chrono::nanoseconds pts{0};
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

class YACUT_API MediaGrabber {
 public:
  // 工厂打开：失败直接返回错误码。
  static core::Expected<std::unique_ptr<MediaGrabber>> open(std::string_view media_path,
                                                            MediaGrabberConfig config = {});

  // 便捷直构：MediaGrabber("xxx.mp4")，打开失败时 valid() 为 false，status() 返回具体错误码。
  explicit MediaGrabber(std::string_view media_path, MediaGrabberConfig config = {});
  ~MediaGrabber();

  MediaGrabber(const MediaGrabber&) = delete;
  MediaGrabber& operator=(const MediaGrabber&) = delete;
  MediaGrabber(MediaGrabber&&) noexcept;
  MediaGrabber& operator=(MediaGrabber&&) noexcept;

  bool valid() const noexcept;
  core::Status status() const noexcept;
  bool using_gpu_renderer() const noexcept;
  bool batch_running() const noexcept;

  // 应用 SAR 与显示旋转元数据后的逻辑显示宽高与容器时长。
  std::uint32_t width() const noexcept;
  std::uint32_t height() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;

  // 抓取指定时刻的单帧画面（内存 BGRA8）。
  core::Expected<GrabbedFrame> grab(std::chrono::nanoseconds pts,
                                    const MediaGrabOptions& options = {});

  // 抓取并编码保存为 PNG / JPEG / BMP / YUV420P 文件（同目录 .part 原子落盘）。
  core::Status save(std::chrono::nanoseconds pts, std::string_view output_path,
                    const MediaGrabSaveOptions& options = {});

  // 批量抓取多个时间戳并按序号保存到目标目录，返回生成文件路径列表。
  // 内部对 timestamps 做越界容错钳位、排序与去重，保证返回数目与顺序和请求严格一致。
  core::Expected<std::vector<std::string>> save_batch(
      const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
      std::string_view prefix = "frame_", const MediaGrabSaveOptions& options = {});

  // 异步批量抓取多个时间戳（非阻塞返回，内部排序去重后同 epoch 多槽流水请求）：
  // - 对每个原始请求项触发一次 on_item（理论上按 pts 升序到达，但不作顺序契约，请按 request_index 归位）；
  // - 全部请求完成或取消/出错排空后，保证恰好触发一次 on_finish（严格晚于所有 on_item）；
  // - on_item / on_finish 在内部批处理线程上执行，回调内禁止调用 wait_batch()、close() 或销毁本对象。
  core::Status grab_batch_async(std::vector<std::chrono::nanoseconds> timestamps,
                                GrabBatchItemCallback on_item,
                                GrabBatchFinishCallback on_finish,
                                const MediaGrabOptions& options = {});

  // 取消当前正在进行的异步批量抓帧（无运行中批次时为空操作）。
  core::Status cancel_batch() noexcept;

  // 等待当前异步批量抓帧结束（含 on_finish 返回）；无运行中批次时立即返回 ok。
  // 若从 on_finish 的批处理线程调用，返回 invalid_argument，而不是 join 自身。
  core::Status wait_batch();

  // 抓取多帧并拼成 N×M 网格拼图（Contact Sheet，可选左上角 5×7 点阵时间码）。
  core::Status save_contact_sheet(std::string_view output_path,
                                  const MediaContactSheetOptions& options = {});

  // 查询容器关键帧索引（零解码开销）：按区间 / 最小间隔 / 上限过滤返回关键帧时间戳列表。
  std::vector<std::chrono::nanoseconds> keyframe_timestamps(
      const KeyframeFilterOptions& filter = {}) const;

  // 批量导出区间内关键帧（4 槽流水 + 仅解关键帧 + 完整色彩/SAR/旋转归一化）。
  core::Expected<std::vector<MediaKeyframeInfo>> save_keyframes(
      std::string_view output_dir, std::string_view prefix = "keyframe_",
      const KeyframeFilterOptions& filter = {}, const MediaGrabSaveOptions& options = {});

  // 显式释放底层解码会话与工作线程（析构时自动调用）。
  void close() noexcept;

 private:
  class Impl;
  explicit MediaGrabber(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::editor
