// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 后台导出暂停与断点续导的数据契约（docs/lifecycle_and_recovery_design.md §4.4）：
//
// - ExportCheckpoint 携带校验指纹、配置快照、已封口视频分段路径、无损 PCM 中间音频状态、
//   两遍响度归一化 Pass 1 缓存（measured_lufs）以及精确帧/采样续导位置；
// - 提供 JSON 序列化/反序列化（to_json / from_json），由宿主决定是否持久化到磁盘以支持跨进程恢复；
// - 本头文件不暴露任何第三方 JSON 或 libav 头。

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/export.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/muxer.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::core {
struct ColorManagementConfig;
}  // namespace yacut::core

namespace yacut::draft {
struct DraftDocument;
}  // namespace yacut::draft

namespace yacut::editor {

struct EditorContent;
struct ExportConfig;

// 断点续导校验与恢复所需的关键导出配置快照。
struct ExportCheckpointConfig {
  std::string container_format = "mp4";
  bool fast_start = true;
  bool video_enabled = true;
  hal::VideoCodec video_codec = hal::VideoCodec::h264;
  hal::VideoProfile video_profile = hal::VideoProfile::auto_select;
  std::uint32_t video_width = 0;
  std::uint32_t video_height = 0;
  core::RationalFps video_fps{30, 1};
  hal::ColorInfo video_color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                             hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                             hal::BitDepth::bit8};
  bool preserve_alpha = false;
  bool audio_enabled = true;
  bool has_audio_stream = false;
  hal::AudioCodec audio_codec = hal::AudioCodec::aac;
  std::uint32_t audio_sample_rate = 48000;
  std::uint32_t audio_channel_count = 2;
  core::ChannelLayout audio_channel_layout{};
  std::uint32_t audio_bitrate_bps = 192000;
  std::optional<float> target_lufs;
  float true_peak_limit_dbtp = -1.0F;
  // 音频管线原始 PCM 采样率与声道数（audio_pcm_path 按管线原始 f32 交错格式无损暂存）。
  std::uint32_t audio_source_sample_rate = 48000;
  std::uint32_t audio_source_channels = 2;
};

struct YACUT_API ExportCheckpoint {
  static constexpr std::uint32_t kCurrentSchemaVersion = 1;

  std::uint32_t schema_version = kCurrentSchemaVersion;
  std::string output_path;
  std::string staging_dir;
  std::string draft_fingerprint;
  ExportCheckpointConfig config{};
  std::uint64_t next_video_frame_index = 0;
  std::uint64_t total_video_frames = 0;
  std::int64_t next_audio_sample = 0;
  std::uint64_t audio_pcm_frames = 0;
  std::optional<double> measured_lufs;
  std::vector<std::string> segment_paths;
  std::vector<std::uint64_t> segment_frame_counts;
  std::string audio_pcm_path;
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};

  // 基础结构自检（不访问磁盘；磁盘完整性在 start_from_checkpoint 中校验）。
  bool valid() const noexcept;

  // 序列化为 JSON 字符串，供宿主持久化（如落盘 / UserDefaults）。
  std::string to_json() const;

  // 从 JSON 字符串反序列化；语法非法、缺必填字段或 schema_version 不兼容返回 invalid_argument。
  static core::Expected<ExportCheckpoint> from_json(std::string_view json_text);
};

namespace detail {

struct RegisteredPackageFingerprintEntry {
  std::string id;
  std::string local_path;
  std::string sha256;
};

struct DraftContextFingerprintInput {
  const draft::DraftDocument* document = nullptr;
  std::uint8_t working_precision = 0;
  std::uint8_t working_color_space = 0;
  const core::ColorManagementConfig* color_management = nullptr;
  std::string_view resource_root;
  // 已按 package_id 字典序排列的已注册逻辑特效包快照。
  std::span<const RegisteredPackageFingerprintEntry> registered_effect_packages;
};

// 计算规范化整份 DraftDocument（serialize_draft(doc, -1)）与编辑器级色彩/资源包配置的
// 确定性 SHA-256 十六进制上下文哈希；仅在挂载/更新 Exporter 时惰性调用。
std::string compute_draft_context_hash(const DraftContextFingerprintInput& input);

// 计算草稿上下文哈希、导出配置与外部引用文件元数据（size + mtime）的确定性 SHA-256 十六进制指纹。
std::string compute_export_fingerprint(std::string_view draft_context_hash,
                                       const EditorContent& content, const ExportConfig& config,
                                       std::chrono::nanoseconds export_in,
                                       std::chrono::nanoseconds export_out,
                                       core::RationalFps resolved_fps, std::uint32_t target_w,
                                       std::uint32_t target_h, bool has_audio_stream,
                                       std::span<const std::string> extra_external_paths = {});

// 根据目标输出路径推导同目录隐藏暂存目录（.<filename>.yacut_resume）。
std::string make_resume_staging_dir(const std::string& output_path);

// 安全清理断点关联的分段文件、PCM 音频与暂存目录（永不抛出、不触碰 output_path）。
void discard_checkpoint_files(const ExportCheckpoint& checkpoint) noexcept;

}  // namespace detail

}  // namespace yacut::editor
