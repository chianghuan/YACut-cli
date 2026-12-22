// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 离线导出控制面（docs/export.md）：
//
// - YACutExporter 是 YACutEditor 内置的终身稳定门面（地址永不改变，跨 retarget 零悬空）；
// - 非激活态下不持有任何编码器、封装器或导出线程；调用 start() 返回 ErrorCode::not_ready，
//   但 snapshot() 安全保留最近一次导出的终态快照（completed / cancelled / failed）；
// - 写入同目录 .part 临时文件，编码器 flush 排空 -> write_trailer -> close 释放文件句柄 ->
//   同卷原子重命名覆盖目标路径，彻底杜绝残缺 MP4 或破坏已有同名文件。

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/audio_layout.hpp"
#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/editor/export_checkpoint.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/hal/video_encoder.hpp"

namespace yacut::editor {

struct EditorRuntime;
class YACutEditor;
class EditorPipeline;

// 供 UI / CLI 使用的清晰度档位纯计算助手：以短边对齐目标档位，按草稿 canvas 宽高比推导偶数宽高。
enum class ResolutionPreset : std::uint8_t {
  match_canvas = 0,
  p480,
  p720,
  p1080,
  p1440_2k,
  p2160_4k,
};

struct ExportSize {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept;

struct VideoRateControl {
  hal::VideoRateControlMode mode = hal::VideoRateControlMode::preset_auto;
  hal::VideoQualityPreset quality_preset = hal::VideoQualityPreset::high;
  // constant_quality 模式下使用：归一化画质 [0.0, 1.0]（1.0 最高，编码后端内部映射 CRF/QP）。
  float quality = 0.8F;
  // vbr / cbr 模式下使用（64 位防止 4K/8K All-Intra 高码率溢出 uint32）。
  std::uint64_t target_bitrate_bps = 0;
  // vbr 峰值码率上限；为 0 时默认按 target_bitrate_bps * 1.5 设置 VBV 上限。
  std::uint64_t max_bitrate_bps = 0;
};

struct ExportVideoOptions {
  bool enabled = true;  // false 时支持纯音频导出（如 .m4a）
  hal::VideoCodec codec = hal::VideoCodec::h264;
  hal::VideoProfile profile = hal::VideoProfile::auto_select;
  hal::EncoderSpeedPreset speed_preset = hal::EncoderSpeedPreset::balanced;

  // 输出分辨率单一真值：
  // - width == 0 && height == 0（默认）：按 resolution_preset 短边对齐草稿 canvas 宽高比（match_canvas 沿用原尺寸）；
  // - 单边为 0：按草稿 canvas 比例等比推算另一边（偶数对齐）；
  // - 双边 > 0（须为偶数）：输出指定宽高，比例不符时在送编码器前一步按 fill_mode 重采样。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  ResolutionPreset resolution_preset = ResolutionPreset::match_canvas;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  // 导出帧率（为空时沿用 EditorConfig::fps；显式指定时在挂载或 retarget 到 Exporter 时切换帧率）。
  std::optional<core::RationalFps> fps = std::nullopt;

  VideoRateControl rate_control{};

  // GOP 结构：keyframe_interval == 0 表示 All-Intra（全 I 帧）；默认 2 秒一个关键帧。
  std::chrono::milliseconds keyframe_interval{2000};
  // B 帧上限：< 0 表示按编码器与 profile 默认（通常为 2）；设为 0 禁用 B 帧。
  int max_b_frames = -1;
  bool closed_gop = true;

  // 输出色彩空间（同时写入码流 VUI 与容器 colr box）；默认 BT.709 / SDR / Limited / 8-bit。
  hal::ColorInfo color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                       hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                       hal::BitDepth::bit8};
  // 可选 HDR 静态元数据（MaxCLL / MaxFALL / Mastering Display），非空时随导出流写入容器 mdcv / clli。
  std::optional<hal::HdrStaticMetadata> hdr_metadata;

  // 保留透明 Alpha 通道导出（支持 ProRes 4444/4444 XQ .mov、VP9 Alpha .webm/.mkv、macOS HEVC Alpha .mov）；
  // 当 profile 为 prores_4444 / prores_4444_xq 时自动启用。
  bool preserve_alpha = false;

  std::string preferred_backend;        // 空串：优先 BackendRegistry 硬编
  bool allow_software_fallback = true;  // 硬编不可用时允许回落 FFmpeg 软编
};

enum class AudioExportCodec : std::uint8_t {
  aac_lc = 0,
  mp3,
  pcm_s16le,
  pcm_f32le,
  flac,
  opus,
  alac,
};

struct ExportAudioOptions {
  bool enabled = true;  // false 或草稿无有效音轨时仅封装单视频流
  AudioExportCodec codec = AudioExportCodec::aac_lc;
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  core::ChannelLayout channel_layout{};
  std::uint32_t bitrate_bps = 192000;
  // 可选目标综合响度（ITU-R BS.1770-4 LUFS，如 YouTube/TikTok -14.0、播客 -16.0）；
  // 非空时导出音频管线自动执行两遍响度归一化（Pass 1 计量综合响度，Pass 2 增益补偿 + 4x 真峰值砖墙限幅）。
  std::optional<float> target_lufs;
  // 真峰值砖墙限幅上限（dBTP，默认 -1.0 dBTP，用于两遍响度归一化第二遍防削波）。
  float true_peak_limit_dbtp = -1.0F;
  std::string preferred_backend;        // 空串：优先 BackendRegistry 平台音频编码器
  bool allow_software_fallback = true;  // 平台编码器不可用时允许回落 FFmpeg 软编
};

struct ExportContainerOptions {
  std::string format = "mp4";  // "mp4" / "mov" / "mkv" / "webm" / "m4a" / "mp3" / "wav"（mp3/wav 仅纯音频导出）
  bool fast_start = true;      // MP4/MOV 将 moov 索引前置支持流式秒开
  std::vector<std::pair<std::string, std::string>> metadata;
};

enum class SubtitleExportMode : std::uint8_t {
  burn_in = 0,  // 默认：渲染进视频帧（完整字体/排版/动效/HDR 参考白）
  soft_mux,     // 写入容器独立字幕流（MP4 mov_text / MKV srt·ass / WebM webvtt）
  none,         // 不导出字幕轨（输出干净画面 Clean Feed，仍可叠加 sidecar）
};

enum class SubtitleSoftCodec : std::uint8_t {
  auto_select = 0,  // 按容器自动选择：mp4/mov->mov_text, mkv->subrip, webm->webvtt
  mov_text,
  subrip,
  ass,
  webvtt,
};

enum class SubtitleSidecarFormat : std::uint8_t {
  none = 0,
  srt,
  vtt,
  ass,
};

struct ExportSubtitleOptions {
  SubtitleExportMode mode = SubtitleExportMode::burn_in;
  SubtitleSoftCodec soft_codec = SubtitleSoftCodec::auto_select;
  // 与 mode 正交，可自由叠加（如 none + srt 输出无字干净成片+外置字幕，或 burn_in + srt）。
  SubtitleSidecarFormat sidecar_format = SubtitleSidecarFormat::none;
  // 空列表表示全部字幕轨；非空时仅导出指定 track_id（多语言并存时可筛选主轨）。
  std::vector<std::string> track_ids;
};

struct ExportConfig {
  std::string output_path;
  ExportContainerOptions container{};
  ExportVideoOptions video{};
  ExportAudioOptions audio{};
  ExportSubtitleOptions subtitle{};
  // 导出时间线区间；export_out <= 0 表示导出至草稿总时长 duration()。
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};
};

enum class ExportState : std::uint8_t {
  idle = 0,
  running,
  completed,
  cancelled,
  failed,
  paused,
};

struct ExportSnapshot {
  ExportState state = ExportState::idle;
  std::uint64_t committed_frames = 0;
  std::uint64_t total_frames = 0;
  std::uint64_t bytes_written = 0;
  std::chrono::nanoseconds exported_pts{0};
  std::chrono::nanoseconds export_duration{0};
  std::chrono::nanoseconds draft_duration{0};
  double progress = 0.0;
  std::string active_video_backend;
  std::string active_audio_backend;
  core::Status error{};
};

class YACUT_API YACutExporter {
 public:
  using ProgressCallback = std::function<void(const ExportSnapshot&)>;

  ~YACutExporter();

  YACutExporter(const YACutExporter&) = delete;
  YACutExporter& operator=(const YACutExporter&) = delete;

  // 注册或清除进度回调（在内部锁外触发；门面跨 retarget 常驻，已注册回调保持有效）。
  void set_progress_callback(ProgressCallback callback);

  // 异步启动导出驱动；若传入非空 on_progress 则覆盖当前进度回调。
  // 非激活态返回 not_ready；重复启动返回 invalid_argument。
  core::Status start(ProgressCallback on_progress = {});

  // 请求取消并打断在途任务，等待安全排空后清理残缺临时文件。
  core::Status cancel();

  // 在当前帧边界安全排空编码器、封口已完成分段、刷盘 PCM 音频位置并释放编解码/GPU 导出资源，
  // 返回可持久化的 ExportCheckpoint；非运行态调用返回 not_ready。
  core::Expected<ExportCheckpoint> pause_and_checkpoint();

  // 从断点异步恢复导出（可跨 suspend/deep 或跨进程重启）；
  // 启动前同步校验 draft_fingerprint、配置快照与磁盘分段/PCM 完整性。
  core::Status start_from_checkpoint(const ExportCheckpoint& checkpoint,
                                     ProgressCallback on_progress = {});

  // 主动放弃未完成断点并安全清理磁盘暂存目录及临时分段/PCM 文件（不触碰 output_path）。
  static void discard_checkpoint(const ExportCheckpoint& checkpoint) noexcept;

  // 阻塞等待导出结束（completed / cancelled / failed / paused），返回最终状态。
  core::Status wait();

  // 跨线程只读进度快照。
  ExportSnapshot snapshot() const;

  bool active() const noexcept;
  bool running() const noexcept;

 private:
  friend class YACutEditor;

  class Impl;
  YACutExporter();

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<EditorPipeline> graph,
                        EditorContent content, ExportConfig config, std::uint64_t epoch,
                        std::string draft_context_hash,
                        std::vector<std::string> extra_external_paths = {});
  // 空闲/暂停态草稿 L1 参数或特效包注册表变更时同步刷新快照与上下文哈希（不中断运行态）。
  void update_draft_context(EditorContent content, std::string draft_context_hash,
                            std::vector<std::string> extra_external_paths = {});
  // 退出导出态：若正在 running 返回 invalid_argument（防误触掐断导出）；
  // 否则等待工作线程收束、卸下导出 Sink 并立即释放全部编码/封装资源，保留终态快照。
  core::Status deactivate();

  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::editor
