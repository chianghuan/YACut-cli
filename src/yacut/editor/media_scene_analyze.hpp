// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 视频/草稿场景切分、静止段/黑帧检测与场景感知 Contact Sheet 选帧引擎（C-1 / C-2）：
// - analyze_media_scenes: 复用 MediaGrabber 低分辨率采样（~160px 边），通过 64-bin 亮度直方图
//   卡方距离 + 帧差 MAD + 平均亮度实现零外部依赖场景切分、静止区间与黑帧检测；
// - analyze_draft_scenes: 零像素扫描快路径，直接从草稿视频轨片段边界提取场景切点；
// - select_scene_indices_for_sheet: 按场景数量与时长/运动显著度智能选帧并生成单元格标签。

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::editor {

struct SceneAnalyzeOptions {
  std::uint32_t sample_step_ms = 250U;
  double scene_threshold = 0.35;
  double static_mad_threshold = 2.0;
  std::uint32_t min_static_ms = 1500U;
  double black_luma_threshold = 12.0;
};

struct DetectedScene {
  std::uint32_t id = 0;
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::int64_t duration_ms = 0;
  std::int64_t representative_ms = 0;
  double motion_score = 0.0;
  bool is_static = false;
  bool is_black = false;
};

struct TimeRangeSegment {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::int64_t duration_ms = 0;
};

struct SceneAnalysisReport {
  std::int64_t duration_ms = 0;
  std::vector<DetectedScene> scenes;
  std::vector<TimeRangeSegment> static_ranges;
  std::vector<TimeRangeSegment> black_frames;
};

// C-1: 对单个视频素材执行低分辨率场景切分、静止段与黑帧分析。
YACUT_API core::Expected<SceneAnalysisReport> analyze_media_scenes(
    std::string_view media_path, const SceneAnalyzeOptions& options = {});

// C-1: 零像素扫描快路径，从草稿视频轨片段边界直接提取场景列表。
YACUT_API core::Expected<SceneAnalysisReport> analyze_draft_scenes(
    std::string_view draft_path, std::string_view resource_root = {});

// C-2: 为场景感知 Contact Sheet 选择代表帧时间戳与标签（返回被选中的 1-based 场景 ID 列表）。
YACUT_API std::vector<std::uint32_t> select_scene_indices_for_sheet(
    const SceneAnalysisReport& report, std::uint32_t max_cells,
    std::vector<std::int64_t>& out_timestamps, std::vector<std::string>& out_labels);

}  // namespace yacut::editor
