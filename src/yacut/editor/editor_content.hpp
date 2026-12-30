// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 素材表与播放内容快照（design D1/D3）。
//
// 素材表只保存调度所需的平台路径：容器尺寸、编码与参数集由各轨道的读取源
// 在装配解码链时探测并自持，避免在加载期重复打开文件。

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/core/video_types.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/text/font_registry.hpp"

namespace yacut::editor {

struct AssetEntry {
  std::string path;
};

using AssetTable = std::unordered_map<core::AssetId, AssetEntry>;

enum class TrackKind : std::uint8_t { video, audio };
using TrackKindTable = std::unordered_map<core::TrackId, TrackKind>;

struct EffectPackageAssetBinding {
  std::string ref;
  bool is_logical_id = false;
};
struct AssetIdtEntry {
  std::string lut_path;
  core::TransferFunction output_transfer = core::TransferFunction::unspecified;
  core::ColorPrimaries output_primaries = core::ColorPrimaries::unspecified;
  std::optional<core::ColorInfo> color_override = std::nullopt;
};
using EffectPackageBindingTable = std::unordered_map<core::AssetId, EffectPackageAssetBinding>;
using AssetIdtTable = std::unordered_map<core::AssetId, AssetIdtEntry>;
using TrackModifierTable = std::unordered_map<core::TrackId, core::TrackModifierSpec>;
using ClipEffectTable = std::unordered_map<core::ClipId, std::vector<core::ClipEffectSpec>>;
using GeneratorClipTable = std::unordered_map<core::ClipId, core::GeneratorClipSpec>;

struct SubtitleClipEntry {
  std::string id;
  std::int64_t timeline_start_ms = 0;
  std::int64_t timeline_end_ms = 0;
  std::string text;
  std::string font_family;
  double font_size = 48.0;
  bool bold = false;
  bool italic = false;
  bool underline = false;
  std::string color = "#FFFFFFFF";
  std::string stroke_color = "#000000FF";
  double stroke_width = 0.0;
};

struct SubtitleTrackEntry {
  std::string id;
  std::string language;
  std::string asset_path;
  std::vector<SubtitleClipEntry> clips;
};

struct FontAssetEntry {
  std::string path;
  std::uint32_t face_index = 0;
};

// 阶段 1 轨道文字片段与阶段 2 字幕内联片段共用的运行时已解析文本/样式快照。
struct TextClipRuntimeData {
  core::ClipId clip_id = 0;
  core::TrackId track_id = 0;
  std::string draft_track_id;
  std::string draft_clip_id;
  core::Timestamp timeline_start{0};
  core::Timestamp timeline_end{0};
  draft::TextStyleParams style{};
  std::vector<draft::TextSpan> spans;
  std::vector<draft::DraftSubtitleWord> words;
};

// 阶段 2 字幕轨运行时快照（完整保留 L1 样式、九宫格定位、spans/words 与外部字幕元数据）。
struct SubtitleTrackRuntimeData {
  std::string track_id;
  std::string language;
  std::string asset_path;
  bool is_default = false;
  bool forced = false;
  bool sdh = false;
  std::int64_t offset_ms = 0;
  std::int64_t source_in_ms = 0;
  draft::TextStyleParams track_style{};
  draft::SubtitlePositionParams position{};
  std::vector<TextClipRuntimeData> inline_clips;
};

// 不可变文本与字幕运行时快照：随 load() / update_params() 原子发布，零 L2 重建开销。
struct TextRuntimeSnapshot {
  std::uint64_t generation = 0;
  std::uint32_t logical_canvas_width = 0;
  std::uint32_t logical_canvas_height = 0;
  text::FontRegistrySnapshot fonts;
  std::unordered_map<core::ClipId, TextClipRuntimeData> text_clips;
  std::vector<SubtitleTrackRuntimeData> subtitle_tracks;
};

// 播放器与编辑器所需的全部内容快照，创建/重建时整份拷贝，运行期只读。
// NOLINTNEXTLINE(bugprone-exception-escape) — MSVC std::unordered_map move ctor is not noexcept
struct EditorContent {
  core::Timeline timeline;
  AssetTable assets;
  std::unordered_map<std::string, FontAssetEntry> font_assets;
  TrackKindTable track_kinds;
  TrackModifierTable track_modifiers;
  ClipEffectTable clip_effects;
  GeneratorClipTable generator_clips;
  EffectPackageBindingTable effect_package_bindings;
  AssetIdtTable asset_idts;
  std::vector<SubtitleTrackEntry> subtitle_tracks;
  std::shared_ptr<const TextRuntimeSnapshot> text_snapshot;
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  std::chrono::nanoseconds duration{0};

  // 未标注类型的程序化内容按既有纯视频语义处理。
  TrackKind track_kind(core::TrackId track) const noexcept {
    const auto found = track_kinds.find(track);
    return found == track_kinds.end() ? TrackKind::video : found->second;
  }

  core::Timeline video_timeline() const {
    core::Timeline result;
    for (const core::Clip& clip : timeline.clips()) {
      if (track_kind(clip.track) == TrackKind::video) {
        static_cast<void>(result.add_clip(clip));
      }
    }
    return result;
  }

  // 音频时间线：包含显式音频轨片段，以及所有音量 > 0 的视频轨片段（伴随视频一起变速/倒放）。
  core::Timeline audio_timeline() const {
    core::Timeline result;
    for (const core::Clip& clip : timeline.clips()) {
      if (clip.offline || clip.is_generator || clip.is_image || clip.is_text || clip.volume <= 0.0F) {
        continue;
      }
      const TrackKind kind = track_kind(clip.track);
      if (kind == TrackKind::audio || kind == TrackKind::video) {
        static_cast<void>(result.add_clip(clip));
      }
    }
    return result;
  }

  bool has_audio_tracks() const noexcept {
    for (const core::Clip& clip : timeline.clips()) {
      if (!clip.offline && !clip.is_generator && !clip.is_image && !clip.is_text &&
          clip.volume > 0.0F) {
        return true;
      }
    }
    return false;
  }

  bool has_subtitle_tracks() const noexcept { return !subtitle_tracks.empty(); }
};

}  // namespace yacut::editor
