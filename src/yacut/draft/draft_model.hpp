// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 草稿结构化内存文档模型（纯 C++ 值语义，零 JSON / FFmpeg / OS SDK 依赖）。
//
// 设计原则：
// 1. 按触发代价物理分为三段不可变值块：
//    - L3 DraftMediaSpec（canvas / assets）：重资源层；
//    - L2 DraftTopology（tracks / clips）：时间线拓扑骨架层；
//    - L1 DraftParams（轨道与片段参数）：热更参数层；
// 2. 常驻模型永远保存「已归一化的确定值」，不用 optional 表达“未指定”：
//    - DraftParams 仅保存非默认条目（set_* 自动 canonical 裁剪默认值），确保
//      “省略字段”与“显式写默认值”在 operator== 下严格等价，零假 diff；
//    - 只读查询 track_params() / clip_params() 永远返回确定引用，下游零判空。
// 3. DraftDocument 持有三段 shared_ptr<const ...> 快照，支持 O(1) 指针短路判级与
//    低开销结构共享（为后续增量热更新与 Undo/Redo 提供基础）。

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/core/video_types.hpp"

namespace yacut::draft {

enum class TrackKind : std::uint8_t { video = 0, audio, subtitle };

enum class ClipKind : std::uint8_t { video = 0, image, audio, text };

enum class AssetKind : std::uint8_t { media = 0, font, subtitle };

enum class TextAlign : std::uint8_t { left = 0, center, right };

// 声明式转场展开模式（L2）：
// - handle: 借用源素材余量向剪辑点前后展开，不改变总时长与后续片段位置；
// - ripple: 不借用余量，后继片段整体左移 duration_ms 缩短总时长。
enum class TransitionLayout : std::uint8_t { handle = 0, ripple };

// ---- L3：画布与素材表（重资源层） ----------------------------------------

struct DraftCanvas {
  std::uint32_t width = 0;
  std::uint32_t height = 0;

  bool operator==(const DraftCanvas&) const noexcept = default;
};

// 素材级输入色彩变换（IDT）描述：草稿层不耦合厂商 Preset，
// 仅显式声明 .cube 3D LUT 相对路径及可选的输出传递函数 / 色域（决定烘焙时是否补转线性与色域矩阵）。
struct DraftAssetIdt {
  std::string lut_path;
  core::TransferFunction output_transfer = core::TransferFunction::unspecified;
  core::ColorPrimaries output_primaries = core::ColorPrimaries::unspecified;

  bool operator==(const DraftAssetIdt&) const noexcept = default;
};

// 素材级纯元数据色彩覆盖：用于修正容器缺失或错误的 nclx 色彩标签（无需 .cube 文件）。
struct DraftAssetColorOverride {
  core::ColorPrimaries primaries = core::ColorPrimaries::unspecified;
  core::TransferFunction transfer = core::TransferFunction::unspecified;
  core::MatrixCoefficients matrix = core::MatrixCoefficients::unspecified;
  core::ColorRange range = core::ColorRange::unspecified;

  bool empty() const noexcept {
    return primaries == core::ColorPrimaries::unspecified &&
           transfer == core::TransferFunction::unspecified &&
           matrix == core::MatrixCoefficients::unspecified &&
           range == core::ColorRange::unspecified;
  }
  bool operator==(const DraftAssetColorOverride&) const noexcept = default;
};

struct DraftAsset {
  std::string id;
  // 草稿内相对 POSIX 路径（不绑定本机 resource_root，便于跨机序列化与精确比对）。
  std::string path;
  std::optional<DraftAssetIdt> idt = std::nullopt;
  std::optional<DraftAssetColorOverride> color_override = std::nullopt;
  // 素材角色：默认 media；font 表示工程内字体文件；subtitle 表示外部字幕引用。
  AssetKind kind = AssetKind::media;
  // 仅 kind == AssetKind::font 时可选声明逻辑字体族名。
  std::string font_family{};
  // 仅 kind == AssetKind::subtitle 时可选声明 BCP-47 语言标签（如 "zh-Hans" / "en"）。
  std::string language{};

  bool operator==(const DraftAsset&) const noexcept = default;
};

struct DraftMediaSpec {
  DraftCanvas canvas;
  // 按 asset_id 有序的素材字典（与输入顺序无关，消除乱序导致的 L3 假 diff）。
  std::map<std::string, DraftAsset> assets;

  bool operator==(const DraftMediaSpec&) const noexcept = default;
};

// ---- L2：轨道与片段拓扑骨架 ----------------------------------------------

struct DraftClipEffect {
  std::string id;
  // 对应 L3 assets{} 的 .yafx 素材 ID 或通过 EffectPackageRegistry 注册的逻辑 package_id。
  std::string asset_id;

  bool operator==(const DraftClipEffect&) const noexcept = default;
};

struct DraftClip {
  std::string id;
  ClipKind kind = ClipKind::video;
  std::string asset_id;
  std::uint32_t layer = 0;
  // 绝对时间线窗口 [timeline_start_ms, timeline_end_ms)（毫秒）。
  std::int64_t timeline_start_ms = 0;
  std::int64_t timeline_end_ms = 0;
  // 方案 B：仅保存源起点（毫秒），image 恒为 0；源另一端由 (end - start) * speed 推导。
  std::int64_t source_in_ms = 0;
  double speed = 1.0;
  bool preserve_pitch = true;
  bool reversed = false;
  // 音画分离开关（仅 video 片段有效）：置 false 时视频片段不产生伴随音频。
  bool has_audio = true;
  // 片段级视觉特效算子链（按声明顺序串联执行，仅 video 轨片段有效）。
  std::vector<DraftClipEffect> effects;
  // 仅 ClipKind::text 有效：内联 UTF-8 文本内容与可选字体引用（L3 font_asset_id 或字体族名）。
  std::string text{};
  std::string font_asset_id{};
  std::string font_family{};

  bool operator==(const DraftClip&) const noexcept = default;
};

struct DraftTransition {
  std::string id;
  std::string from_clip;
  std::string to_clip;
  // 对应 L3 assets{} 的素材 ID 或通过 EffectPackageRegistry 注册的逻辑 package_id；
  // 为空或 "cross_dissolve" 表示内置叠化转场。
  std::string asset_id;
  std::int64_t duration_ms = 0;
  // 原始剪辑点在转场窗口内的比例 ∈ [0.0, 1.0]（仅 handle 模式生效：0.5 居中，1.0 前置，0.0 后置）。
  double alignment = 0.5;
  TransitionLayout layout = TransitionLayout::handle;
  // handle 模式外推超出源素材边界时的解码越界策略（转场默认 freeze_edge 以支持任意时长）。
  core::EdgeOverflowPolicy overflow = core::EdgeOverflowPolicy::freeze_edge;

  bool operator==(const DraftTransition&) const noexcept = default;
};

struct DraftTrack {
  std::string id;
  TrackKind kind = TrackKind::video;
  // 按 (timeline_start_ms, timeline_end_ms, id) 规范排序，消除同轨片段乱序导致的 L2 假 diff。
  std::vector<DraftClip> clips;
  // 仅视频轨有效；按 (from_clip, to_clip, id) 规范排序，消除乱序导致的 L2 假 diff。
  std::vector<DraftTransition> transitions;
  // 仅 TrackKind::subtitle 有效：可选 BCP-47 语言标签（如 "zh-Hans" / "en"）与外部字幕素材 ID。
  std::string language{};
  std::string asset_id{};

  void normalize_clips() {
    std::sort(clips.begin(), clips.end(), [](const DraftClip& lhs, const DraftClip& rhs) {
      if (lhs.timeline_start_ms != rhs.timeline_start_ms) {
        return lhs.timeline_start_ms < rhs.timeline_start_ms;
      }
      if (lhs.timeline_end_ms != rhs.timeline_end_ms) {
        return lhs.timeline_end_ms < rhs.timeline_end_ms;
      }
      return lhs.id < rhs.id;
    });
  }

  void normalize_transitions() {
    std::sort(transitions.begin(), transitions.end(),
              [](const DraftTransition& lhs, const DraftTransition& rhs) {
                if (lhs.from_clip != rhs.from_clip) {
                  return lhs.from_clip < rhs.from_clip;
                }
                if (lhs.to_clip != rhs.to_clip) {
                  return lhs.to_clip < rhs.to_clip;
                }
                return lhs.id < rhs.id;
              });
  }

  bool operator==(const DraftTrack&) const noexcept = default;
};

struct DraftTopology {
  // tracks[] 原顺序即界面回显顺序。
  std::vector<DraftTrack> tracks;

  bool operator==(const DraftTopology&) const noexcept = default;
};

// ---- L1：归一化热更参数表 ------------------------------------------------

struct DraftTransform {
  core::AnimTrack<double> scale_x{1.0};
  core::AnimTrack<double> scale_y{1.0};
  // 归一化画布坐标（编译期乘以 canvas.width / canvas.height 转为像素制 AnimatedLayerTransform）。
  core::AnimTrack<double> translate_x{0.0};
  core::AnimTrack<double> translate_y{0.0};
  // 顺时针旋转角度（度）与归一化源画面锚点 [0, 1]（默认中心 0.5）。
  core::AnimTrack<double> rotation_deg{0.0};
  core::AnimTrack<double> anchor_x{0.5};
  core::AnimTrack<double> anchor_y{0.5};
  bool flip_x = false;
  bool flip_y = false;

  bool operator==(const DraftTransform&) const noexcept = default;
};

struct DraftTrackParams {
  core::AnimTrack<double> volume{1.0};
  bool mute = false;

  bool operator==(const DraftTrackParams&) const noexcept = default;
};

// L1 热更文本/字幕样式参数（纯值语义；省略字段与默认值严格等价，支持零假 diff）。
struct TextStyleParams {
  // 可选热更文案覆写（为空时沿用 L2 DraftClip::text）。
  std::string text{};
  // 可选字体覆写（为空时沿用 L2 DraftClip 声明）。
  std::string font_asset_id{};
  std::string font_family{};
  // 字号（逻辑像素，基于画布坐标系；默认 48.0，支持关键帧动画）。
  core::AnimTrack<double> font_size{48.0};
  // 字重（100..900，默认 400 Regular，700 Bold）。
  std::uint16_t font_weight = 400;
  bool italic = false;
  bool underline = false;
  // 行高倍率（默认 1.2）与字间距（像素，默认 0.0）。
  double line_height = 1.2;
  double letter_spacing = 0.0;
  TextAlign align = TextAlign::center;
  // sRGB 十六进制颜色（"#RRGGBB" 或 "#RRGGBBAA"）：填充、描边、阴影、底板。
  std::string color = "#FFFFFFFF";
  std::string stroke_color = "#000000FF";
  double stroke_width = 0.0;
  std::string shadow_color = "#00000080";
  double shadow_offset_x = 0.0;
  double shadow_offset_y = 0.0;
  double shadow_blur = 0.0;
  std::string background_color{};
  double background_radius = 0.0;
  double background_padding = 0.0;
  // HDR 参考白亮度（nits，默认 203.0）。
  double reference_white_nits = 203.0;

  bool operator==(const TextStyleParams&) const noexcept = default;
};

struct DraftClipParams {
  DraftTransform transform{};
  core::AnimTrack<double> opacity{1.0};
  core::AnimTrack<double> crop_left{0.0};
  core::AnimTrack<double> crop_top{0.0};
  core::AnimTrack<double> crop_right{0.0};
  core::AnimTrack<double> crop_bottom{0.0};
  core::BlendMode blend_mode = core::BlendMode::source_over;
  core::AnimTrack<double> volume{1.0};
  bool mute = false;
  std::int64_t fade_in_ms = 0;
  std::int64_t fade_out_ms = 0;
  // 仅 ClipKind::text 有效：L1 热更文本/字幕样式参数。
  TextStyleParams text_style{};

  bool operator==(const DraftClipParams&) const noexcept = default;
};

struct DraftEffectParams {
  bool bypass = false;
  std::map<std::string, core::AnimValue> args;

  // NOLINTNEXTLINE(bugprone-exception-escape) — std::variant::operator== is not noexcept
  bool operator==(const DraftEffectParams&) const noexcept = default;
};

struct DraftParams {
  // 键为 track_id；仅保存与默认值不同的条目（canonical 规范化）。
  std::map<std::string, DraftTrackParams> tracks;
  // 键为 (track_id, clip_id)，与 DraftIdRegistry 的同轨唯一、跨轨隔离约定一致。
  std::map<std::pair<std::string, std::string>, DraftClipParams> clips;
  // 键为转场/特效实例 ID（如 "tr_1"）；仅保存与默认值不同的条目（canonical 规范化）。
  std::map<std::string, DraftEffectParams> effects;

  const DraftTrackParams& track_params(const std::string& track_id) const noexcept {
    static const DraftTrackParams kDefault{};
    const auto it = tracks.find(track_id);
    return it == tracks.end() ? kDefault : it->second;
  }

  const DraftClipParams& clip_params(const std::string& track_id,
                                     const std::string& clip_id) const noexcept {
    static const DraftClipParams kDefault{};
    const auto it = clips.find(std::make_pair(track_id, clip_id));
    return it == clips.end() ? kDefault : it->second;
  }

  const DraftEffectParams& effect_params(const std::string& effect_id) const {
    static const DraftEffectParams kDefault{};
    const auto it = effects.find(effect_id);
    return it == effects.end() ? kDefault : it->second;
  }

  // Canonical 写入：若值等于默认参数则移除该键，避免假 diff。
  void set_track_params(std::string track_id, const DraftTrackParams& value) {
    if (value == DraftTrackParams{}) {
      tracks.erase(track_id);
      return;
    }
    tracks.insert_or_assign(std::move(track_id), value);
  }

  void set_clip_params(std::string track_id, std::string clip_id, const DraftClipParams& value) {
    auto key = std::make_pair(std::move(track_id), std::move(clip_id));
    if (value == DraftClipParams{}) {
      clips.erase(key);
      return;
    }
    clips.insert_or_assign(std::move(key), value);
  }

  void set_effect_params(std::string effect_id, const DraftEffectParams& value) {
    if (value == DraftEffectParams{}) {
      effects.erase(effect_id);
      return;
    }
    effects.insert_or_assign(std::move(effect_id), value);
  }

  bool operator==(const DraftParams&) const noexcept = default;
};

// ---- 不可变三段式根文档与变更层级判定 ------------------------------------

enum class DraftChangeLevel : std::uint8_t {
  none = 0,
  l1_params,    // 仅 params 变化
  l2_topology,  // tracks 拓扑变化（media 未变）
  l3_media,     // canvas 或 assets 变化
};

struct DraftDocument {
  std::uint32_t version = 1;
  std::shared_ptr<const DraftMediaSpec> media = std::make_shared<DraftMediaSpec>();
  std::shared_ptr<const DraftTopology> topology = std::make_shared<DraftTopology>();
  std::shared_ptr<const DraftParams> params = std::make_shared<DraftParams>();

  bool operator==(const DraftDocument& other) const noexcept {
    const auto equal_block = [](const auto& lhs, const auto& rhs) noexcept {
      if (lhs == rhs) {
        return true;
      }
      if (!lhs || !rhs) {
        return false;
      }
      return *lhs == *rhs;
    };
    return version == other.version && equal_block(media, other.media) &&
           equal_block(topology, other.topology) && equal_block(params, other.params);
  }
};

// 精确语义判级：先比较 shared_ptr 指针相等（O(1) 短路），再做归一化值比较。
inline DraftChangeLevel diff_draft_level(const DraftDocument& prev,
                                         const DraftDocument& next) noexcept {
  const auto block_changed = [](const auto& lhs, const auto& rhs) noexcept {
    if (lhs == rhs) {
      return false;
    }
    if (!lhs || !rhs) {
      return true;
    }
    return !(*lhs == *rhs);
  };

  if (block_changed(prev.media, next.media)) {
    return DraftChangeLevel::l3_media;
  }
  if (block_changed(prev.topology, next.topology)) {
    return DraftChangeLevel::l2_topology;
  }
  if (block_changed(prev.params, next.params)) {
    return DraftChangeLevel::l1_params;
  }
  return DraftChangeLevel::none;
}

struct ParseResult {
  DraftDocument document;
  std::vector<std::string> warnings;
};

}  // namespace yacut::draft
