// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 草稿级离线音频诊断与分析引擎（复用真实 AudioPipeline 离线模式，零视频帧解码）：
// - inspect_draft_audio_at (B-2): 指定时刻窗口的逐轨/混音快照（增益、淡入淡出、RMS/Peak、削波/静音检测）；
// - analyze_draft_audio (B-3): 全时间线流式离线混音分析（响度、LRA、短期 LUFS、波形包络、
//   静音段、可选节拍/Drop 检测、视频切点边界与中段意外静音区间）。

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/editor/media_audio_analyze.hpp"
#include "yacut/export.hpp"

namespace yacut::editor {

struct DraftActiveAudioTrack {
  std::string track_id;
  std::string clip_id;
  std::string asset_id;
  bool muted = false;
  std::int64_t source_offset_ms = 0;
  double speed = 1.0;
  bool reversed = false;
  float clip_volume = 1.0F;
  float track_volume = 1.0F;
  float fade_gain = 1.0F;
  float effective_gain_linear = 0.0F;
  float effective_gain_db = -120.0F;
  float track_rms_db = -120.0F;
  float track_peak_db = -120.0F;
};

struct DraftAudioMomentSnapshot {
  std::int64_t timestamp_ms = 0;
  std::uint32_t window_ms = 100U;
  std::vector<DraftActiveAudioTrack> active_tracks;
  float mix_rms_db = -120.0F;
  float mix_peak_db = -120.0F;
  bool clipping_risk = false;
  bool silent_gap = true;
};

struct DraftAudioAnalysisReport {
  AudioAnalysisReport audio;
  std::vector<std::int64_t> video_cuts_ms;
  std::vector<SilenceSegment> unexpected_silent_ranges;
};

// B-2: 在草稿指定时刻列表上渲染短窗音频，返回逐轨有效增益、逐轨 RMS/Peak 与混音诊断快照。
YACUT_API core::Expected<std::vector<DraftAudioMomentSnapshot>> inspect_draft_audio_at(
    std::string_view draft_path, std::string_view resource_root,
    const std::vector<std::int64_t>& timestamps_ms, std::uint32_t window_ms = 100U);

// B-3: 复用离线 AudioPipeline 全程流式分析草稿混音（恒定低内存、零视频解码），
// 同时提取视频轨切点边界与中段意外静音区间。
YACUT_API core::Expected<DraftAudioAnalysisReport> analyze_draft_audio(
    std::string_view draft_path, std::string_view resource_root,
    const AudioAnalyzeOptions& options = {});

}  // namespace yacut::editor
