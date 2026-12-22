// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 断点续导最终合并模块（Segment Remux + 单次连续音频编码）：
//
// - 视频分段使用 MediaStreamReader + Muxer（底层 libavformat）做包级零重编 Stream Copy，
//   严格累加分段帧偏移并统一 B 帧重排 DTS 基线，确保跨分段 PTS/DTS 严格单调与 CFR 零抖动；
// - 音频从暂存的无损管线原始 f32 PCM 文件连续读入，单次经过重采样、响度归一化（复用 Pass 1
//   缓存的 measured_lufs）与音频编码器，彻底消除 AAC priming 拼接缝与限幅器边界跳变；
// - 本模块仅在发生过断点暂停的多段导出路径触发，正常单段导出零额外开销。

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/error.hpp"
#include "yacut/editor/export_subtitle.hpp"
#include "yacut/editor/export_wav.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/hal/audio_encoder.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::editor::detail {

hal::AudioCodec to_hal_audio_codec(AudioExportCodec codec) noexcept;

std::unique_ptr<hal::IAudioEncoder> create_export_audio_encoder(
    const core::BackendRegistry& backends, const ExportAudioOptions& opts,
    const hal::AudioEncoderConfig& cfg, core::Status& out_status);

// 根据缓存的 Pass 1 综合响度值重建与 Pass 1 完全一致的归一化计划。
LoudnessNormalizationPlan build_loudness_plan_from_measured(double measured_lufs, float target_lufs,
                                                            float true_peak_limit_dbtp) noexcept;

struct RemuxExportRequest {
  std::vector<std::filesystem::path> video_segments;
  std::filesystem::path audio_pcm_path;
  core::AudioFormat audio_pcm_format{};
  std::uint64_t audio_pcm_frames = 0;
  const ExportConfig& config;
  hal::ExportVideoTimeBase video_tb{};
  std::uint32_t target_w = 0;
  std::uint32_t target_h = 0;
  hal::ColorInfo export_color{};
  bool preserve_alpha = false;
  LoudnessNormalizationPlan norm_plan{};
  const PreparedSubtitleExport& subtitle_export;
  const core::BackendRegistry& backends;
  std::filesystem::path output_staged_path;
  const std::atomic<bool>& cancel_requested;
  std::string* out_active_audio_backend = nullptr;
};

// 包级合并所有视频分段 + 单次连续编码暂存 PCM 音频 + 软字幕，输出至 output_staged_path（支持 fast_start）。
core::Status remux_export_segments(const RemuxExportRequest& req);

// 纯音频 WAV 断点续导最终封口：从无损管线原始 f32 PCM 文件连续重采样/归一化并写出标准 WAV。
core::Status finalize_wav_from_pcm(const std::filesystem::path& audio_pcm_path,
                                   const core::AudioFormat& audio_pcm_format,
                                   std::uint64_t audio_pcm_frames, const ExportAudioOptions& opts,
                                   const LoudnessNormalizationPlan& norm_plan,
                                   const std::filesystem::path& output_staged_path,
                                   const std::atomic<bool>& cancel_requested);

}  // namespace yacut::editor::detail
