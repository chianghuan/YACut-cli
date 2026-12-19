// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 导出模块内部共享的音频输出格式解析、分块音频驱动、临时文件守卫与纯音频 WAV 直写路径。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/dsp/loudness.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/audio_request.hpp"
#include "yacut/core/runtime/cancel_view.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/editor_pipeline.hpp"

namespace yacut::editor::detail {

inline constexpr std::int64_t kExportAudioBlockFrames = 1024;

// RAII 临时文件守卫：离开作用域时若未 disarm（即未完成原子提交），自动清理 .part 文件。
// 调用方须保证在持文件句柄的 Muxer / ofstream 之前声明，确保先关闭句柄再删除文件。
class StagedFileGuard {
 public:
  explicit StagedFileGuard(std::filesystem::path path) : path_(std::move(path)) {}
  ~StagedFileGuard() { cleanup(); }

  StagedFileGuard(const StagedFileGuard&) = delete;
  StagedFileGuard& operator=(const StagedFileGuard&) = delete;

  void disarm() noexcept { armed_ = false; }

  void cleanup() noexcept {
    if (armed_ && !path_.empty()) {
      std::error_code ec;
      std::filesystem::remove(path_, ec);
      armed_ = false;
    }
  }

 private:
  std::filesystem::path path_;
  bool armed_ = true;
};

class AudioSinkDetachGuard {
 public:
  explicit AudioSinkDetachGuard(EditorPipeline* graph = nullptr, bool armed = false) noexcept
      : graph_(graph), armed_(armed) {}
  ~AudioSinkDetachGuard() { detach(); }

  AudioSinkDetachGuard(const AudioSinkDetachGuard&) = delete;
  AudioSinkDetachGuard& operator=(const AudioSinkDetachGuard&) = delete;

  void arm() noexcept { armed_ = true; }

  void detach() noexcept {
    if (armed_ && graph_ != nullptr && graph_->audio() != nullptr) {
      graph_->audio()->detach_sink();
      armed_ = false;
    }
  }

 private:
  EditorPipeline* graph_ = nullptr;
  bool armed_ = false;
};

struct ResolvedAudioFormat {
  std::uint32_t sample_rate = 0;
  core::ChannelLayout layout{};
};

core::Expected<ResolvedAudioFormat> resolve_audio_output_format(
    const ExportAudioOptions& opts, const core::AudioFormat& source_fmt) noexcept;

struct LoudnessNormalizationPlan {
  bool enabled = false;
  float linear_gain = 1.0F;
  float true_peak_limit_dbtp = -1.0F;
  double measured_lufs = core::kSilenceLufs;
};

// 两遍响度归一化 Pass 1：仅快速拉取音频区间 [export_in, export_out] 并计量综合响度，
// 推导线性增益（钳制至 [-24 dB, +24 dB]；静音或 <= -70 LUFS 时跳过增益补偿）。
core::Expected<LoudnessNormalizationPlan> measure_export_loudness(
    EditorPipeline& graph, const ExportAudioOptions& audio_opts,
    const ResolvedAudioFormat& out_format, std::chrono::nanoseconds export_in,
    std::chrono::nanoseconds export_out, std::uint64_t run_epoch, core::CancelView cancel_view,
    const std::atomic<bool>& cancel_requested);

// 两遍响度归一化 Pass 2 复用处理级：线性增益 + 4x 过采样真峰值限幅 + 前瞻延迟对齐补偿。
class AudioNormalizationStage final {
 public:
  void configure(const LoudnessNormalizationPlan& plan, std::uint32_t sample_rate,
                 std::uint32_t channels);

  bool enabled() const noexcept { return enabled_; }

  core::Status process(
      std::span<const float> interleaved_pcm, std::size_t frames,
      const std::function<core::Status(std::span<const float>, std::size_t)>& emit);

  core::Status flush(
      const std::function<core::Status(std::span<const float>, std::size_t)>& emit);

 private:
  core::Status emit_after_discard(
      std::size_t frames,
      const std::function<core::Status(std::span<const float>, std::size_t)>& emit);

  bool enabled_ = false;
  std::uint32_t channels_ = 2;
  float linear_gain_ = 1.0F;
  std::size_t discard_frames_ = 0;
  std::unique_ptr<core::TruePeakLimiter> limiter_;
  std::vector<float> scratch_;
};

struct AudioPumpProgress {
  std::uint32_t sample_rate = 48000;
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};
  std::function<void(std::chrono::nanoseconds exported_pts, double progress, bool has_progress)>
      on_block;
};

// 同步按块驱动音频离线渲染直至 target_sample。
// 当 flush_tail == false 时，若剩余不足 kExportAudioBlockFrames（AAC 非末帧约束）则提前返回。
core::Status pump_audio_range(AudioPipeline& audio, std::int64_t& next_sample,
                              std::int64_t target_sample, std::uint64_t run_epoch,
                              core::CancelView cancel_view,
                              const std::atomic<bool>& cancel_requested, bool flush_tail,
                              const AudioPumpProgress* progress = nullptr);

struct WavHeaderBuffer {
  std::uint8_t bytes[68]{};
  std::size_t size = 44;
};

bool should_use_wav_extensible(std::uint32_t channels, core::ChannelLayout requested_layout,
                               core::ChannelLayout effective_layout) noexcept;

WavHeaderBuffer build_wav_header(std::uint32_t sample_rate, std::uint32_t channels,
                                 core::ChannelLayout layout, bool is_f32, bool extensible,
                                 std::uint64_t data_bytes) noexcept;

struct WavExportContext {
  EditorPipeline& graph;
  const ExportConfig& config;
  const std::filesystem::path& output_path;
  const std::filesystem::path& staged_path;
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};
  std::uint64_t run_epoch = 1;
  core::CancelView cancel_view{};
  const std::atomic<bool>& cancel_requested;
  std::function<void(std::string_view backend)> on_backend_ready;
  std::function<void(std::chrono::nanoseconds exported_pts, double progress, bool has_progress)>
      on_progress;
};

struct WavExportResult {
  ExportState state = ExportState::failed;
  core::Status error{};
  std::uint64_t bytes_written = 0;
};

// 纯音频 WAV（PCM s16le / f32le）直写路径：支持任意采样率与多声道 WAVEFORMATEXTENSIBLE。
WavExportResult run_wav_export(const WavExportContext& ctx);

}  // namespace yacut::editor::detail
