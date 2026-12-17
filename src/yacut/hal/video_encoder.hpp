// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 视频编码抽象接口（design: 编码与封装接口 · 能力查询经后端工厂）。
//
// 约束：
// 1. 编码器实例跨帧复用；不要求逐帧重建。
// 2. submit_frame 提交的是渲染完成的帧（FrameRef），不得在该调用内做长耗时同步等待。
// 3. retrieve_packet 是异步取包；编码器不得内部重排或丢弃已接受的帧。
// 4. 编码器 MUST 上报编码延迟（导出窗口用它估算在途帧数）。
// 5. 流参数（codec / 宽高 / 帧时长 / 参数集）经 stream_params() 提供给封装器，
//    封装器不得自行推断编码格式。
// 6. 本头文件不含任何平台 SDK 头文件；能力经 query_capabilities() 上报。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/frame_ref.hpp"
#include "yacut/hal/encoded_packet.hpp"
#include "yacut/hal/media_info.hpp"

namespace yacut::hal {

enum class VideoCodec : std::uint8_t {
  h264 = 0,
  hevc,
  av1,
  vp9,
  prores,
};

enum class VideoQualityPreset : std::uint8_t {
  low = 0,
  standard,
  high,
  ultra,
};

enum class VideoRateControlMode : std::uint8_t {
  preset_auto = 0,   // 按 quality_preset + 分辨率/帧率/codec 自动推导（若 bitrate > 0 则按 vbr）
  constant_quality,  // 恒定画质（quality in [0.0, 1.0]，各后端内部映射 CRF/QP/Quality）
  vbr,               // 可变码率（bitrate + max_bitrate VBV 上限）
  cbr,               // 恒定码率
};

enum class EncoderSpeedPreset : std::uint8_t {
  fast = 0,
  balanced,
  quality,
};

enum class VideoProfile : std::uint8_t {
  auto_select = 0,
  h264_baseline,
  h264_main,
  h264_high,
  hevc_main,
  hevc_main10,
  prores_proxy,
  prores_lt,
  prores_422,
  prores_422_hq,
  prores_4444,
  prores_4444_xq,
};

// 编码能力描述（导出图编译期经后端工厂查询）。
struct VideoEncoderCapabilities {
  VideoCodec codec = VideoCodec::h264;
  std::uint32_t max_width = 0;
  std::uint32_t max_height = 0;
  std::uint32_t max_session_count = 0;  // 并发编码会话上限（预览 + 导出）
  bool supports_hdr = false;            // 是否支持 PQ/HLG 与 10/12bit 输入
  bool supports_alpha = false;          // 是否支持透明通道编码（ProRes 4444 / VP9 Alpha / HEVC Alpha）
};

struct VideoEncoderConfig {
  VideoEncoderCapabilities selected_capabilities;
  VideoCodec codec = VideoCodec::h264;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t fps_numerator = 30;
  std::uint32_t fps_denominator = 1;
  std::uint64_t bitrate = 0;  // bit/s；0 表示由后端按质量预设决定
  // 期望输入色彩描述；与后端能力不匹配时 configure 返回 unsupported_format。
  ColorInfo input_color;
  // 可选 HDR 静态元数据（MaxCLL / MaxFALL / Mastering Display），由编码器透传至 VideoStreamParams 写入容器。
  std::optional<HdrStaticMetadata> hdr_metadata;

  // 码控与画质扩展参数：
  VideoProfile profile = VideoProfile::auto_select;
  EncoderSpeedPreset speed_preset = EncoderSpeedPreset::balanced;
  VideoRateControlMode rate_control = VideoRateControlMode::preset_auto;
  VideoQualityPreset quality_preset = VideoQualityPreset::high;
  float quality = 0.8F;                              // constant_quality 归一化画质 [0.0, 1.0]
  std::uint64_t max_bitrate = 0;                     // vbr 峰值上限；0 表示默认 1.5x bitrate
  std::chrono::milliseconds keyframe_interval{2000}; // 0 表示 All-Intra 全关键帧
  int max_b_frames = -1;                             // < 0 按后端与 profile 默认；0 禁用 B 帧
  bool closed_gop = true;
  // 保留 Alpha 透明通道（仅支持 ProRes 4444/XQ、WebM/MKV VP9 Alpha、Apple VideoToolbox HEVC Alpha）。
  bool preserve_alpha = false;
};

// 视频编码自动码率估算（Soft / HW / VideoToolbox 共用）。
inline std::uint64_t estimate_auto_video_bitrate(const VideoEncoderConfig& config) noexcept {
  double bpp = 0.16;
  switch (config.quality_preset) {
    case VideoQualityPreset::low:
      bpp = 0.05;
      break;
    case VideoQualityPreset::standard:
      bpp = 0.10;
      break;
    case VideoQualityPreset::high:
      bpp = 0.18;
      break;
    case VideoQualityPreset::ultra:
      bpp = 0.32;
      break;
  }
  if (config.codec == VideoCodec::hevc) {
    bpp *= 0.65;
  } else if (config.codec == VideoCodec::av1 || config.codec == VideoCodec::vp9) {
    bpp *= 0.55;
  }
  const double fps =
      static_cast<double>(config.fps_numerator) / static_cast<double>(config.fps_denominator);
  const double pixels_per_sec =
      static_cast<double>(config.width) * static_cast<double>(config.height) * fps;
  return std::max<std::uint64_t>(200'000ULL, static_cast<std::uint64_t>(pixels_per_sec * bpp));
}

// 导出视频有理时间基推导结果：时间基固定为 1 / timescale（分子恒为 1，适配 MP4 mdhd.timescale），
// 且满足 ticks_per_frame / timescale == fps_den / fps_num（零舍入误差）。
struct ExportVideoTimeBase {
  std::uint32_t fps_num = 30;
  std::uint32_t fps_den = 1;
  std::uint32_t timescale = 30000;
  std::int64_t ticks_per_frame = 1000;
};

// 为任意合法有理帧率推导导出时间基（>= 10000 且 <= INT32_MAX，防止 MP4 movenc 私自改写低 timescale）：
// - NTSC（24000/1001, 30000/1001, 60000/1001, 120000/1001）-> 1/24000, 1/30000, 1/60000, 1/120000，每帧 1001 ticks；
// - 常见整数帧率（24, 25, 30, 50, 60, 120）-> 1/24000..1/120000，每帧 1000 ticks；
// - 其余帧率取最小正整数 k 令 num * k >= 10000（不越 int32 上界），每帧 den * k ticks。
inline ExportVideoTimeBase compute_export_video_time_base(std::uint32_t fps_numerator,
                                                          std::uint32_t fps_denominator) noexcept {
  if (fps_numerator == 0 || fps_denominator == 0) {
    return ExportVideoTimeBase{};
  }
  const std::uint32_t g = std::gcd(fps_numerator, fps_denominator);
  const std::uint32_t num = fps_numerator / g;
  const std::uint32_t den = fps_denominator / g;

  constexpr std::uint64_t kMinTimescale = 10000ULL;
  const std::uint64_t max_i32 = static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
  const std::uint64_t max_k = std::max<std::uint64_t>(1ULL, max_i32 / num);

  std::uint64_t k = 1ULL;
  if (num < kMinTimescale) {
    if (num >= 10U && num <= 1000U) {
      k = std::min<std::uint64_t>(1000ULL, max_k);
    } else {
      const std::uint64_t needed = (kMinTimescale + num - 1ULL) / num;
      k = std::min<std::uint64_t>(needed, max_k);
    }
  }

  ExportVideoTimeBase out;
  out.fps_num = num;
  out.fps_den = den;
  out.timescale = static_cast<std::uint32_t>(std::min<std::uint64_t>(max_i32, num * k));
  out.ticks_per_frame = static_cast<std::int64_t>(static_cast<std::uint64_t>(den) * k);
  return out;
}

// 视频流参数：编码阶段产出、封装阶段消费的流级元信息。
// parameter_sets 由编码后端在 stream_params() 返回前复制到自有存储，
// 调用方把内容交给封装器后即可释放原始数据。
struct VideoStreamParams {
  VideoCodec codec = VideoCodec::h264;
  VideoProfile profile = VideoProfile::auto_select;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::chrono::nanoseconds frame_duration{0};  // 兼容字段；优先使用下方有理帧率与时间基
  std::uint32_t fps_numerator = 0;             // 0 表示未显式提供，封装器回退由 frame_duration 推导
  std::uint32_t fps_denominator = 1;
  std::uint32_t time_base_num = 0;             // 0 表示由封装器按 fps 自动推导 {1, timescale}
  std::uint32_t time_base_den = 1;
  std::vector<std::span<const std::uint8_t>> parameter_sets;  // H.264: SPS,PPS；H.265: VPS,SPS,PPS
  // 非 AnnexB 编码（如 AV1 的 av1C/OBU 序列头）直接传递原始 extradata。
  std::vector<std::uint8_t> extradata;
  ColorInfo color;
  // 可选 HDR 静态元数据（封装器写入 mdcv / clli side data）。
  std::optional<HdrStaticMetadata> hdr_metadata;
  // 流是否携带有效 Alpha 透明通道（决定 ProRes ap4h/ap4x、WebM alpha_mode=1、HEVC Alpha 封装标记）。
  bool has_alpha = false;
};

// 视频编码接口（平台后端必须实现）。
//
// 生命周期：
//   1. 构造 → query_capabilities() → configure(config)
//   2. 循环：submit_frame() × N，retrieve_packet() 取包
//   3. flush() 冲出在途帧（导出窗口结束时调用一次）
//   4. 析构：后端清理
class IVideoEncoder {
 public:
  IVideoEncoder() = default;
  IVideoEncoder(const IVideoEncoder&) = delete;
  IVideoEncoder& operator=(const IVideoEncoder&) = delete;
  virtual ~IVideoEncoder() = default;

  // 能力查询（导出图编译期调用，不是热路径）。
  virtual VideoEncoderCapabilities query_capabilities() const noexcept = 0;

  // 配置会话；宽高/帧率为 0 返回 invalid_argument，能力不支持返回 unsupported_format。
  // 重复调用可重置（允许导出参数变化）。
  virtual core::Status configure(const VideoEncoderConfig& config) = 0;

  // 提交一帧待编码画面；未 configure 返回 not_ready。
  // 后端不接管 frame 所有权（FrameRef 自带引用计数，可安全持有到编码完成）。
  virtual core::Status submit_frame(const core::FrameRef& frame,
                                    std::chrono::nanoseconds pts) = 0;

  // 可选精确有理时间戳提交（供 CFR 导出按帧序号/精确刻度无损送帧，避免 ns 往返量化误差）。
  // 默认实现换算为 ns 委托给 submit_frame(frame, pts)。
  virtual core::Status submit_frame_ticks(const core::FrameRef& frame, std::int64_t pts_ticks,
                                          std::uint32_t time_base_num,
                                          std::uint32_t time_base_den) {
    if (time_base_num == 0 || time_base_den == 0) {
      return core::ErrorCode::invalid_argument;
    }
    const std::int64_t den = static_cast<std::int64_t>(time_base_den);
    const std::int64_t num = static_cast<std::int64_t>(time_base_num);
    const std::int64_t whole = pts_ticks / den;
    const std::int64_t rem = pts_ticks % den;
    const std::int64_t ns = whole * 1'000'000'000LL * num + (rem * 1'000'000'000LL * num) / den;
    return submit_frame(frame, std::chrono::nanoseconds{ns});
  }

  // 异步取包：产出一个压缩包或错误。编码器不保证输出 pts 与提交顺序一致，
  // 但不得丢失或合并已接受的帧。
  virtual core::Task<core::Expected<EncodedPacket>> retrieve_packet() = 0;

  // 冲出编码器内部缓存的帧；导出窗口结束前必须调用。
  virtual core::Status flush() = 0;

  // 当前编码延迟估计；导出窗口用它估算在途帧数。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;

  // 流参数；必须在 configure 成功后调用。
  virtual VideoStreamParams stream_params() const = 0;

  // 当前后端名称（供导出快照回显与日志诊断）。
  virtual std::string_view backend_name() const noexcept { return "unknown"; }

  // 是否原生支持 TextureKind::platform_buffer 零拷贝硬编输入（如 Apple IOSurface CVPixelBuffer）。
  virtual bool accepts_platform_buffer() const noexcept { return false; }
};

// 将任意 IVideoEncoder 包装为 core::Backend，供 BackendRegistry 注册与装配层解耦获取。
class VideoEncoderBackend final : public core::Backend {
 public:
  VideoEncoderBackend(std::string name, std::unique_ptr<IVideoEncoder> encoder)
      : name_(std::move(name)), encoder_(std::move(encoder)) {}

  core::BackendKind kind() const noexcept override { return core::BackendKind::encoder; }
  std::string_view name() const noexcept override { return name_; }

  IVideoEncoder* encoder() noexcept { return encoder_.get(); }
  const IVideoEncoder* encoder() const noexcept { return encoder_.get(); }
  std::unique_ptr<IVideoEncoder> take_encoder() noexcept { return std::move(encoder_); }

 private:
  std::string name_;
  std::unique_ptr<IVideoEncoder> encoder_;
};

}  // namespace yacut::hal
