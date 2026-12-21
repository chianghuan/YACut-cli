// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 声明式 C++ 文字序列动画求值器与双层卡拉 OK 扫色引擎（零第三方头文件依赖）。
//
// 契约（§9.2 / §9.3）：
// - 确定性 SplitMix64 + 无偏拒绝采样 Fisher-Yates（严禁 std::mt19937 / std::shuffle）；
// - in + out 比例钳位、overlap / unit_dur 交错公式、空白单元排除；
// - order_space = logical | visual、scope = text | line；
// - tracking_offset 沿行轴累积（对齐感知且无行尾多余字距）；
// - 双层逐行视觉段 karaoke_sweep 与静态最坏 anim_padding 估算。

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/export.hpp"
#include "yacut/text/text_layout.hpp"

namespace yacut::text {

enum class TextAnimatorPhase : std::uint8_t {
  in = 0,
  out = 1,
  loop = 2,
  range = 3,
};

enum class TextAnimatorUnit : std::uint8_t {
  grapheme = 0,
  word = 1,
  line = 2,
};

enum class TextAnimatorOrder : std::uint8_t {
  forward = 0,
  reverse = 1,
  center_out = 2,
  random = 3,
};

enum class TextOrderSpace : std::uint8_t {
  logical = 0,
  visual = 1,
};

enum class TextAnimatorScope : std::uint8_t {
  text = 0,
  line = 1,
};

enum class TextAnimatorPreset : std::uint8_t {
  typewriter = 0,
  fade_up = 1,
  pop_in = 2,
  wave_loop = 3,
};

struct TextAnimatorSpec {
  TextAnimatorPhase phase = TextAnimatorPhase::in;
  TextAnimatorUnit unit = TextAnimatorUnit::grapheme;
  TextAnimatorOrder order = TextAnimatorOrder::forward;
  TextOrderSpace order_space = TextOrderSpace::logical;
  TextAnimatorScope scope = TextAnimatorScope::text;

  double duration_ms = 500.0;
  double delay_ms = 0.0;
  double start_ms = 0.0;   // 仅 phase == range 使用
  double end_ms = 0.0;     // 仅 phase == range 使用
  double period_ms = 1000.0;  // 仅 phase == loop 使用
  double overlap = 0.5;    // [0.0, 1.0]

  core::EasingKind easing = core::EasingKind::ease_out;
  std::array<float, 4> ease{0.25F, 0.1F, 0.25F, 1.0F};
  std::uint64_t seed = 0;  // random 顺序确定性种子

  // 属性目标/起始偏移（in: 从值插值到恒等；out: 从恒等到值；loop: sin 波形调制；range: 恒等到值）
  float offset_x = 0.0F;
  float offset_y = 0.0F;
  float scale_x = 1.0F;
  float scale_y = 1.0F;
  float rotation_deg = 0.0F;
  float opacity = 1.0F;
  float tracking_offset = 0.0F;
  std::optional<RgbaColor> color;
  core::ColorInterpMode color_interp = core::ColorInterpMode::linear_rgba;
};

struct TimedWordRange {
  double start_ms = 0.0;
  double end_ms = 0.0;
  std::uint32_t cp_start = 0;  // 0-based UTF-32 codepoint start
  std::uint32_t cp_end = 0;    // 0-based UTF-32 codepoint end (exclusive)
  RgbaColor highlight_color{255, 255, 0, 255};
};

// 单个字素簇在某帧的求值变换。
struct UnitAnimationState {
  float offset_x = 0.0F;
  float offset_y = 0.0F;
  float scale_x = 1.0F;
  float scale_y = 1.0F;
  float rotation_deg = 0.0F;
  float opacity = 1.0F;
  std::optional<RgbaColor> color_override;
};

// 逐行连续视觉段卡拉 OK 扫色裁剪框。
struct KaraokeSweepRect {
  std::uint32_t line_index = 0;
  float clip_x0 = 0.0F;
  float clip_x1 = 0.0F;
  float clip_y0 = 0.0F;
  float clip_y1 = 0.0F;
  RgbaColor highlight_color{255, 255, 0, 255};
};

struct EvaluatedTextAnimation {
  std::vector<UnitAnimationState> units;  // 与 layout.graphemes 1:1 对应
  std::vector<KaraokeSweepRect> karaoke_rects;
  bool has_active_transform = false;
};

struct AnimBoundsPadding {
  float top = 0.0F;
  float right = 0.0F;
  float bottom = 0.0F;
  float left = 0.0F;
};

// 确定性 SplitMix64 PRNG（跨平台比特级一致）。
YACUT_API std::uint64_t splitmix64_next(std::uint64_t& state) noexcept;

// 确定性无偏 Fisher-Yates 置换（返回 0..count-1 的置换）。
YACUT_API std::vector<std::uint32_t> deterministic_shuffle_indices(std::uint32_t count,
                                                                   std::uint64_t seed);

// 内置高频预设构造器。
YACUT_API TextAnimatorSpec make_preset_animator(TextAnimatorPreset preset,
                                                double duration_ms = 500.0);

// 在 local_ts_ms 处求值全部 animators[] 与可选 words[] 卡拉 OK 扫色。
YACUT_API EvaluatedTextAnimation evaluate_text_animation(
    const CachedTextLayout& layout, TextAlignMode align,
    const std::vector<TextAnimatorSpec>& animators,
    const std::vector<TimedWordRange>& timed_words, double local_ts_ms, double clip_duration_ms);

// 静态最坏动画外扩包围盒估算（含三次贝塞尔解析超调极值与旋转对角半长）。
YACUT_API AnimBoundsPadding compute_anim_padding(const CachedTextLayout& layout,
                                                 const std::vector<TextAnimatorSpec>& animators);

}  // namespace yacut::text
