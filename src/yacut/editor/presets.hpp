// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// NLE 行业标准工作流 Preset、交付 Export Preset 与跨层 Preflight 兼容性校验
// （docs/workflow_and_export_presets.md）：
//
// - 两层正交：WorkflowPreset 决定编辑器内部计算空间（色彩、精度、帧率），
//   ExportPreset 决定目标交付封装/编码参数，同一工程可一源多出；
// - Preset-as-Factory：产出标准 EditorConfig / ExportConfig，调用方可覆写任意字段；
// - 单一真值（SSOT）：零平台 SDK 依赖，供 C++ SDK、桌面 UI 与 yacut-cli / AI Agent 共用。

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/export.hpp"

namespace yacut::editor {

// Layer 1：Editor / Workflow 初始化预设（5 档）。
enum class WorkflowPreset : std::uint8_t {
  sdr_rec709 = 0,
  short_video_vertical,
  display_p3_wide,
  hdr_bt2020,
  aces_2_0_cinema,
};

struct WorkflowPresetInfo {
  WorkflowPreset id = WorkflowPreset::sdr_rec709;
  std::string_view name;
  std::string_view description;
  std::uint32_t reference_width = 1920;
  std::uint32_t reference_height = 1080;
};

// Layer 2：Export 交付预设（17 档，覆盖平台 SDR/HDR、影视母版/代理、透明动效与纯音频/ASR）。
enum class ExportPreset : std::uint8_t {
  // 平台 SDR
  youtube_1080p_sdr = 0,
  youtube_4k_sdr,
  tiktok_1080p_vertical,
  bilibili_1080p60,
  bilibili_4k60,
  web_compat_h264,
  web_modern_av1,
  // 平台 HDR
  youtube_4k_hdr10,
  mobile_hdr_hlg,
  // 影视母版 / 代理
  master_prores_422_hq,
  master_prores_4444_alpha,
  proxy_prores,
  // 透明动效
  alpha_webm_vp9,
  alpha_apple_hevc,
  // 纯音频 / Agent
  audio_master_wav,
  audio_podcast_m4a,
  audio_asr_16k_wav,
};

struct ExportPresetInfo {
  ExportPreset id = ExportPreset::youtube_1080p_sdr;
  std::string_view name;
  std::string_view group;
  std::string_view description;
  // 行业参考综合响度目标（LUFS）；为空表示无固定响度约束（如母版/代理/ASR）。
  std::optional<float> target_lufs;
};

// ---- Workflow Preset 工厂与查表 ----
YACUT_API std::span<const WorkflowPresetInfo> list_workflow_presets() noexcept;
YACUT_API std::optional<WorkflowPreset> parse_workflow_preset(std::string_view name) noexcept;
YACUT_API std::string_view workflow_preset_name(WorkflowPreset preset) noexcept;
YACUT_API const WorkflowPresetInfo& workflow_preset_info(WorkflowPreset preset) noexcept;

// 基于 base 填充 WorkflowPreset 对应的工作空间、精度、帧率与色彩管理配置；
// base 中已设置的 resource_root / asset_opener / prefer_gpu / preferred_renderer 原样保留。
YACUT_API EditorConfig make_editor_config(WorkflowPreset preset, EditorConfig base = {});

// ---- Export Preset 工厂与查表 ----
YACUT_API std::span<const ExportPresetInfo> list_export_presets() noexcept;
YACUT_API std::optional<ExportPreset> parse_export_preset(std::string_view name) noexcept;
YACUT_API std::string_view export_preset_name(ExportPreset preset) noexcept;
YACUT_API const ExportPresetInfo& export_preset_info(ExportPreset preset) noexcept;

// 生成对应交付预设的完整 ExportConfig，调用方可在返回后按需覆写任意字段。
YACUT_API ExportConfig make_export_config(ExportPreset preset, std::string output_path = {});

// ---- Layer 3：跨层一致性 Preflight 校验 ----
enum class PreflightSeverity : std::uint8_t {
  info = 0,
  warning,
  error,
};

struct PreflightDiagnostic {
  PreflightSeverity severity = PreflightSeverity::info;
  // 机器可读稳定诊断码（如 "color.sdr_to_hdr_mismatch"），供 CLI / AI Agent 结构化处理。
  std::string code;
  std::string message;
  // 可选推荐替代 Preset ID（如 "hdr_bt2020" / "alpha_webm_vp9"）。
  std::string suggested_preset;
};

struct YACUT_API PreflightReport {
  std::vector<PreflightDiagnostic> diagnostics;

  bool has_errors() const noexcept;
  bool has_warnings() const noexcept;
  bool ok() const noexcept { return !has_errors(); }
};

// 运行环境能力摘要（默认由编译宏推导；测试或 CLI 可显式注入以模拟不同平台/编码器环境）。
struct PreflightEnvironment {
  bool is_macos = false;
  bool allow_gpl_codecs = true;
  bool has_hw_h264_encoder = true;
  bool has_hw_hevc_encoder = true;
  // 可选草稿画布尺寸：非零时用于校验显式导出宽高与草稿宽高比是否一致。
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  // 可选草稿字幕轨重叠标记：存在多条时间重叠字幕轨时，用于 burn_in 模式下提示告警。
  bool has_overlapping_subtitle_tracks = false;
};

YACUT_API PreflightEnvironment default_preflight_environment() noexcept;

// 导出前跨层一致性预检：不触发任何编码器/IO 创建，纯内存校验 EditorConfig 与 ExportConfig 兼容性。
YACUT_API PreflightReport validate_preset_compatibility(
    const EditorConfig& editor_cfg, const ExportConfig& export_cfg,
    const PreflightEnvironment& env = default_preflight_environment());

}  // namespace yacut::editor
