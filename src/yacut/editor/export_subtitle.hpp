// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 导出模块内部字幕收集、软字幕封包与旁挂文件写出助手（docs/subtitle_and_font_design.md §3.3）。

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/ffmpeg/muxer.hpp"
#include "yacut/hal/muxer.hpp"
#include "yacut/text/subtitle_types.hpp"

namespace yacut::editor::detail {

struct PreparedSubtitleTrack {
  std::string track_id;
  std::string language;
  text::SubtitleDocument document;
};

struct PreparedSubtitleExport {
  bool has_active_tracks = false;
  bool soft_mux_enabled = false;
  hal::SubtitleCodec soft_codec = hal::SubtitleCodec::subrip;
  std::vector<PreparedSubtitleTrack> tracks;
  std::vector<hal::SubtitleStreamParams> soft_streams;
};

// 按容器格式与软字幕编码选项解析实际 HAL 软字幕编码。
core::Expected<hal::SubtitleCodec> resolve_soft_subtitle_codec(
    std::string_view container_format, SubtitleSoftCodec requested) noexcept;

// 从 EditorContent 筛选并收集字幕轨（支持内联 ClipKind::text 与外部 L3 AssetKind::subtitle），
// 裁剪并平移至 [export_in, export_out)，并在 Phase 1A 中对有活跃字幕轨的 burn_in 返回 unsupported_format。
core::Expected<PreparedSubtitleExport> prepare_subtitle_export(
    const EditorContent& content, const ExportConfig& config, std::chrono::nanoseconds export_in,
    std::chrono::nanoseconds export_out);

// 将全部软字幕轨的 cue 编码为容器原生压缩包并提交给已写头的 Muxer。
core::Status emit_soft_subtitle_packets(const PreparedSubtitleExport& prepared,
                                        std::span<const std::uint8_t> stream_indices,
                                        ffmpeg::Muxer& muxer);

// 按 sidecar_format 原子写出旁挂 .srt / .vtt / .ass 字幕文件，返回写出的文件路径列表。
core::Expected<std::vector<std::filesystem::path>> write_subtitle_sidecars(
    const PreparedSubtitleExport& prepared, const std::filesystem::path& output_path,
    SubtitleSidecarFormat sidecar_format);

}  // namespace yacut::editor::detail
