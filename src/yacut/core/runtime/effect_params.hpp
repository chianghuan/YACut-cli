// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Effect 参数版本（design D8/D9）：
//
// - EffectParams 保存视频图层参数曲线（transform / rotation / anchor / opacity / crop）
//   以及音频 L1 参数曲线（track/clip volume、mute、fade_in/fade_out）；
// - EffectParamsVersion 是控制面持有、RenderPlan 构建器与 AudioPipeline 每拍/每块取用一次的
//   不可变快照版本源。发布后严格只读，多线程并发读安全。

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/runtime/request.hpp"  // TrackId / ClipId / EffectId
#include "yacut/core/video_types.hpp"

namespace yacut::core {

// 图层尺寸适配模式：
// - fit_canvas: 等比 letterbox 撑满画布（视频/图片默认）；
// - native_size: 按纹理相对画布的原生逻辑像素尺寸绘制（文字/贴纸，防止不同字数被等比拉伸）。
enum class LayerSizingMode : std::uint8_t {
  fit_canvas = 0,
  native_size,
};

// 源画面四边归一化内缩裁剪比例 [0.0, 1.0)。
struct LayerCrop {
  double left = 0.0;
  double top = 0.0;
  double right = 0.0;
  double bottom = 0.0;

  bool empty_area() const noexcept { return (left + right) >= 1.0 || (top + bottom) >= 1.0; }
  bool is_full() const noexcept {
    return left <= 0.0 && top <= 0.0 && right <= 0.0 && bottom <= 0.0;
  }
  bool operator==(const LayerCrop&) const noexcept = default;
};

// 每帧求值后的静态图层变换参数：默认恒等；平移为画布像素制，旋转为顺时针度数，锚点为归一化 [0, 1]。
struct LayerTransform {
  double scale_x = 1.0;
  double scale_y = 1.0;
  double translate_x = 0.0;
  double translate_y = 0.0;
  double rotation_deg = 0.0;
  double anchor_x = 0.5;
  double anchor_y = 0.5;
  bool flip_x = false;
  bool flip_y = false;

  bool operator==(const LayerTransform&) const noexcept = default;
};

// 每帧求值后的完整图层渲染参数。
struct EvaluatedLayerParams {
  LayerTransform transform{};
  double opacity = 1.0;
  LayerCrop crop{};
  BlendMode blend_mode = BlendMode::source_over;
  std::optional<LayerSizingMode> sizing_mode = std::nullopt;

  bool operator==(const EvaluatedLayerParams&) const noexcept = default;
};

// 每帧求值后的声明式 SVG 节点样式与全局/局部覆写。
struct EvaluatedVectorNodeStyle {
  std::optional<ColorRGBA> fill;
  std::optional<ColorRGBA> stroke;
  std::optional<double> stroke_width;
  std::optional<double> opacity;
  std::optional<bool> visible;

  bool operator==(const EvaluatedVectorNodeStyle&) const noexcept = default;
};

struct EvaluatedVectorStyle {
  double trim_start = 0.0;
  double trim_end = 1.0;
  double trim_offset = 0.0;
  EvaluatedVectorNodeStyle global{};
  std::vector<std::pair<std::string, EvaluatedVectorNodeStyle>> overrides;

  bool is_identity() const noexcept {
    return trim_start == 0.0 && trim_end == 1.0 && trim_offset == 0.0 &&
           global == EvaluatedVectorNodeStyle{} && overrides.empty();
  }
  bool operator==(const EvaluatedVectorStyle&) const noexcept = default;
};

// 可关键帧动画化的图层渲染参数曲线（静态常量时零堆分配）。
struct AnimatedLayerTransform {
  AnimTrack<double> scale_x{1.0};
  AnimTrack<double> scale_y{1.0};
  AnimTrack<double> translate_x{0.0};
  AnimTrack<double> translate_y{0.0};
  AnimTrack<double> rotation_deg{0.0};
  AnimTrack<double> anchor_x{0.5};
  AnimTrack<double> anchor_y{0.5};
  AnimTrack<double> opacity{1.0};
  AnimTrack<double> crop_left{0.0};
  AnimTrack<double> crop_top{0.0};
  AnimTrack<double> crop_right{0.0};
  AnimTrack<double> crop_bottom{0.0};
  bool flip_x = false;
  bool flip_y = false;
  BlendMode blend_mode = BlendMode::source_over;
  std::optional<LayerSizingMode> sizing_mode = std::nullopt;

  static AnimatedLayerTransform from_static(
      const LayerTransform& lt, double op = 1.0, const LayerCrop& cr = {},
      BlendMode blend = BlendMode::source_over,
      std::optional<LayerSizingMode> sizing = std::nullopt) {
    AnimatedLayerTransform out;
    out.scale_x = lt.scale_x;
    out.scale_y = lt.scale_y;
    out.translate_x = lt.translate_x;
    out.translate_y = lt.translate_y;
    out.rotation_deg = lt.rotation_deg;
    out.anchor_x = lt.anchor_x;
    out.anchor_y = lt.anchor_y;
    out.opacity = op;
    out.crop_left = cr.left;
    out.crop_top = cr.top;
    out.crop_right = cr.right;
    out.crop_bottom = cr.bottom;
    out.flip_x = lt.flip_x;
    out.flip_y = lt.flip_y;
    out.blend_mode = blend;
    out.sizing_mode = sizing;
    return out;
  }

  bool is_constant() const noexcept {
    return scale_x.is_constant() && scale_y.is_constant() && translate_x.is_constant() &&
           translate_y.is_constant() && rotation_deg.is_constant() && anchor_x.is_constant() &&
           anchor_y.is_constant() && opacity.is_constant() && crop_left.is_constant() &&
           crop_top.is_constant() && crop_right.is_constant() && crop_bottom.is_constant();
  }

  LayerTransform eval(double local_ms) const noexcept {
    return LayerTransform{
        scale_x.eval(local_ms),
        scale_y.eval(local_ms),
        translate_x.eval(local_ms),
        translate_y.eval(local_ms),
        rotation_deg.eval(local_ms),
        anchor_x.eval(local_ms),
        anchor_y.eval(local_ms),
        flip_x,
        flip_y,
    };
  }

  EvaluatedLayerParams eval_all(double local_ms) const noexcept {
    EvaluatedLayerParams out;
    out.transform = eval(local_ms);
    out.opacity = std::clamp(opacity.eval(local_ms), 0.0, 1.0);
    out.crop = LayerCrop{
        std::clamp(crop_left.eval(local_ms), 0.0, 1.0),
        std::clamp(crop_top.eval(local_ms), 0.0, 1.0),
        std::clamp(crop_right.eval(local_ms), 0.0, 1.0),
        std::clamp(crop_bottom.eval(local_ms), 0.0, 1.0),
    };
    out.blend_mode = blend_mode;
    out.sizing_mode = sizing_mode;
    return out;
  }

  bool operator==(const AnimatedLayerTransform&) const noexcept = default;
};

// 音频 L1 轨道参数（mute 为静态开关，volume 支持关键帧）。
struct AnimatedTrackAudioParams {
  AnimTrack<double> volume{1.0};
  bool mute = false;

  bool operator==(const AnimatedTrackAudioParams&) const noexcept = default;
};

// 音频 L1 片段参数（mute 与 fade_in/out 为静态值，volume 支持关键帧）。
struct AnimatedClipAudioParams {
  AnimTrack<double> volume{1.0};
  bool mute = false;
  std::int64_t fade_in_ms = 0;
  std::int64_t fade_out_ms = 0;

  bool operator==(const AnimatedClipAudioParams&) const noexcept = default;
};

// 动态特效/转场单个具名关键帧参数。
struct NamedAnimParam {
  std::string name;
  AnimValue value{AnimTrack<double>{0.0}};

  bool operator==(const NamedAnimParam&) const noexcept = default;
};

// 动态特效/转场单个具名求值后参数。
struct NamedEvaluatedParam {
  std::string name;
  EvaluatedValue value = 0.0;

  bool operator==(const NamedEvaluatedParam&) const noexcept = default;
};

// 动态特效/转场每帧求值后的静态参数包。
struct EvaluatedEffectParams {
  bool bypass = false;
  std::vector<NamedEvaluatedParam> args;

  bool operator==(const EvaluatedEffectParams&) const noexcept = default;
};

// 动态特效/转场 L1 动画参数包（时间域由所属特效定义，如转场为归一化 progress ∈ [0, 1]）。
struct AnimatedEffectParams {
  bool bypass = false;
  std::vector<NamedAnimParam> args;

  bool is_constant() const noexcept try {
    for (const NamedAnimParam& arg : args) {
      const bool constant = std::visit(
          [](const auto& track) noexcept { return track.is_constant(); }, arg.value);
      if (!constant) {
        return false;
      }
    }
    return true;
  } catch (...) {
    return true;
  }

  EvaluatedEffectParams eval(double t) const {
    EvaluatedEffectParams out;
    out.bypass = bypass;
    out.args.reserve(args.size());
    for (const NamedAnimParam& arg : args) {
      out.args.push_back(NamedEvaluatedParam{arg.name, eval_anim_value(arg.value, t)});
    }
    return out;
  }

  bool operator==(const AnimatedEffectParams&) const noexcept = default;
};

// 生成器片段 L1 声明式 SVG 样式动画与业务参数包（时间域为片段局部毫秒 local_ms）。
struct AnimatedVectorNodeStyle {
  std::optional<AnimTrack<ColorRGBA>> fill;
  std::optional<AnimTrack<ColorRGBA>> stroke;
  std::optional<AnimTrack<double>> stroke_width;
  std::optional<AnimTrack<double>> opacity;
  std::optional<bool> visible;

  bool empty() const noexcept { return *this == AnimatedVectorNodeStyle{}; }

  EvaluatedVectorNodeStyle eval(double local_ms) const {
    EvaluatedVectorNodeStyle out;
    if (fill.has_value()) {
      out.fill = fill->eval(local_ms);
    }
    if (stroke.has_value()) {
      out.stroke = stroke->eval(local_ms);
    }
    if (stroke_width.has_value()) {
      out.stroke_width = std::max(0.0, stroke_width->eval(local_ms));
    }
    if (opacity.has_value()) {
      out.opacity = std::clamp(opacity->eval(local_ms), 0.0, 1.0);
    }
    out.visible = visible;
    return out;
  }

  bool operator==(const AnimatedVectorNodeStyle&) const noexcept = default;
};

struct AnimatedVectorStyle {
  AnimTrack<double> trim_start{0.0};
  AnimTrack<double> trim_end{1.0};
  AnimTrack<double> trim_offset{0.0};
  AnimatedVectorNodeStyle global{};
  std::vector<std::pair<std::string, AnimatedVectorNodeStyle>> overrides;

  bool empty() const noexcept { return *this == AnimatedVectorStyle{}; }

  EvaluatedVectorStyle eval(double local_ms) const {
    EvaluatedVectorStyle out;
    out.trim_start = std::clamp(trim_start.eval(local_ms), 0.0, 1.0);
    out.trim_end = std::clamp(trim_end.eval(local_ms), 0.0, 1.0);
    out.trim_offset = trim_offset.eval(local_ms);
    out.global = global.eval(local_ms);
    out.overrides.reserve(overrides.size());
    for (const auto& [id, node_style] : overrides) {
      out.overrides.emplace_back(id, node_style.eval(local_ms));
    }
    return out;
  }

  bool operator==(const AnimatedVectorStyle&) const noexcept = default;
};

struct EvaluatedGeneratorParams {
  EvaluatedVectorStyle vector_style{};
  std::vector<NamedEvaluatedParam> args;

  bool operator==(const EvaluatedGeneratorParams&) const noexcept = default;
};

struct AnimatedGeneratorParams {
  AnimatedVectorStyle vector_style{};
  AnimatedEffectParams generator_args{};

  EvaluatedGeneratorParams eval(double local_ms) const {
    EvaluatedGeneratorParams out;
    out.vector_style = vector_style.eval(local_ms);
    out.args = generator_args.eval(local_ms).args;
    return out;
  }

  bool operator==(const AnimatedGeneratorParams&) const noexcept = default;
};

class EffectParams {
 public:
  struct Entry {
    TrackId track = 0;
    ClipId clip = 0;
    AnimatedLayerTransform animated;
    LayerTransform static_cache{};

    bool operator==(const Entry&) const noexcept = default;
  };

  struct TrackAudioEntry {
    TrackId track = 0;
    AnimatedTrackAudioParams params;

    bool operator==(const TrackAudioEntry&) const noexcept = default;
  };

  struct ClipAudioEntry {
    TrackId track = 0;
    ClipId clip = 0;
    AnimatedClipAudioParams params;

    bool operator==(const ClipAudioEntry&) const noexcept = default;
  };

  struct EffectEntry {
    EffectId id = 0;
    AnimatedEffectParams params;

    bool operator==(const EffectEntry&) const noexcept = default;
  };

  struct GeneratorEntry {
    TrackId track = 0;
    ClipId clip = 0;
    AnimatedGeneratorParams params;

    bool operator==(const GeneratorEntry&) const noexcept = default;
  };

  // ---- 视频图层参数 ------------------------------------------------------

  void set(TrackId track, ClipId clip, AnimatedLayerTransform transform) {
    const LayerTransform cache = transform.eval(0.0);
    for (Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        entry.animated = std::move(transform);
        entry.static_cache = cache;
        return;
      }
    }
    entries_.push_back(Entry{track, clip, std::move(transform), cache});
  }

  void set(TrackId track, ClipId clip, LayerTransform transform) {
    set(track, clip, AnimatedLayerTransform::from_static(transform));
  }

  std::optional<LayerTransform> eval(TrackId track, ClipId clip,
                                     double local_ms) const noexcept {
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return entry.animated.eval(local_ms);
      }
    }
    return std::nullopt;
  }

  std::optional<EvaluatedLayerParams> eval_layer(TrackId track, ClipId clip,
                                                 double local_ms) const noexcept {
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return entry.animated.eval_all(local_ms);
      }
    }
    return std::nullopt;
  }

  // 返回该片段全生命周期内 |scale_x| / |scale_y| 的静态上界（无覆盖时返回 1.0）。
  // 供 RenderPlan 反向分辨率分桶使用，保证关键帧缩放动画全程不切桶、零清晰度跳变。
  double max_abs_scale(TrackId track, ClipId clip) const noexcept {
    auto track_max_abs = [](const AnimTrack<double>& tr) noexcept -> double {
      if (tr.is_constant()) {
        return std::fabs(tr.constant);
      }
      double m = 0.0;
      for (const auto& kf : tr.keyframes) {
        m = std::max(m, std::fabs(kf.value));
      }
      return m;
    };
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return std::max(track_max_abs(entry.animated.scale_x),
                        track_max_abs(entry.animated.scale_y));
      }
    }
    return 1.0;
  }

  const LayerTransform* find(TrackId track, ClipId clip) const noexcept {
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return &entry.static_cache;
      }
    }
    return nullptr;
  }

  const AnimatedLayerTransform* find_animated(TrackId track, ClipId clip) const noexcept {
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return &entry.animated;
      }
    }
    return nullptr;
  }

  // ---- 音频 L1 参数（支持播放态无感热更与 Sub-block 音量关键帧） ----------

  void set_track_audio(TrackId track, AnimatedTrackAudioParams params) {
    for (TrackAudioEntry& e : track_audio_) {
      if (e.track == track) {
        e.params = std::move(params);
        return;
      }
    }
    track_audio_.push_back(TrackAudioEntry{track, std::move(params)});
  }

  void set_clip_audio(TrackId track, ClipId clip, AnimatedClipAudioParams params) {
    for (ClipAudioEntry& e : clip_audio_) {
      if (e.track == track && e.clip == clip) {
        e.params = std::move(params);
        return;
      }
    }
    clip_audio_.push_back(ClipAudioEntry{track, clip, std::move(params)});
  }

  const AnimatedTrackAudioParams* find_track_audio(TrackId track) const noexcept {
    for (const TrackAudioEntry& e : track_audio_) {
      if (e.track == track) {
        return &e.params;
      }
    }
    return nullptr;
  }

  const AnimatedClipAudioParams* find_clip_audio(TrackId track, ClipId clip) const noexcept {
    for (const ClipAudioEntry& e : clip_audio_) {
      if (e.track == track && e.clip == clip) {
        return &e.params;
      }
    }
    return nullptr;
  }

  bool is_audio_animated(TrackId track, ClipId clip) const noexcept {
    if (const auto* tp = find_track_audio(track); tp != nullptr && !tp->volume.is_constant()) {
      return true;
    }
    if (const auto* cp = find_clip_audio(track, clip); cp != nullptr && !cp->volume.is_constant()) {
      return true;
    }
    return false;
  }

  // 在给定全局时间 track_ms 与片段局部时间 clip_local_ms 下求值总增益（含 track/clip mute）。
  // 若该轨/片段在 EffectParams 中均无条目，返回 std::nullopt（调用方回落 Clip 静态 volume）。
  std::optional<float> eval_audio_gain(TrackId track, ClipId clip, double track_ms,
                                       double clip_local_ms) const noexcept {
    const AnimatedTrackAudioParams* tp = find_track_audio(track);
    const AnimatedClipAudioParams* cp = find_clip_audio(track, clip);
    if (tp == nullptr && cp == nullptr) {
      return std::nullopt;
    }
    if ((tp != nullptr && tp->mute) || (cp != nullptr && cp->mute)) {
      return 0.0F;
    }
    const double tv = (tp != nullptr) ? tp->volume.eval(track_ms) : 1.0;
    const double cv = (cp != nullptr) ? cp->volume.eval(clip_local_ms) : 1.0;
    const double g = ((!std::isfinite(tv) || tv <= 0.0) ? 0.0 : tv) *
                     ((!std::isfinite(cv) || cv <= 0.0) ? 0.0 : cv);
    return static_cast<float>(g);
  }

  // ---- 特效/转场 L1 参数（支持任意 AnimValue 关键帧曲线与播放态热更） -------

  void set_effect(EffectId id, AnimatedEffectParams params) {
    for (EffectEntry& e : effects_) {
      if (e.id == id) {
        e.params = std::move(params);
        return;
      }
    }
    effects_.push_back(EffectEntry{id, std::move(params)});
  }

  const AnimatedEffectParams* find_effect(EffectId id) const noexcept {
    for (const EffectEntry& e : effects_) {
      if (e.id == id) {
        return &e.params;
      }
    }
    return nullptr;
  }

  std::optional<EvaluatedEffectParams> eval_effect(EffectId id, double t) const {
    const AnimatedEffectParams* params = find_effect(id);
    if (params == nullptr) {
      return std::nullopt;
    }
    return params->eval(t);
  }

  // ---- 生成器片段 L1 参数（vector_style + generator_args，按 local_ms 求值） ----

  void set_generator(TrackId track, ClipId clip, AnimatedGeneratorParams params) {
    for (GeneratorEntry& e : generators_) {
      if (e.track == track && e.clip == clip) {
        e.params = std::move(params);
        return;
      }
    }
    generators_.push_back(GeneratorEntry{track, clip, std::move(params)});
  }

  void set_generator(TrackId track, ClipId clip, AnimatedVectorStyle vector_style,
                     AnimatedEffectParams generator_args = {}) {
    set_generator(track, clip,
                  AnimatedGeneratorParams{std::move(vector_style), std::move(generator_args)});
  }

  const AnimatedGeneratorParams* find_generator(TrackId track, ClipId clip) const noexcept {
    for (const GeneratorEntry& e : generators_) {
      if (e.track == track && e.clip == clip) {
        return &e.params;
      }
    }
    return nullptr;
  }

  std::optional<EvaluatedGeneratorParams> eval_generator(TrackId track, ClipId clip,
                                                         double local_ms) const {
    const AnimatedGeneratorParams* params = find_generator(track, clip);
    if (params == nullptr) {
      return std::nullopt;
    }
    return params->eval(local_ms);
  }

  std::size_t size() const noexcept { return entries_.size(); }
  std::size_t effect_count() const noexcept { return effects_.size(); }
  std::size_t generator_count() const noexcept { return generators_.size(); }

  bool operator==(const EffectParams&) const noexcept = default;

 private:
  std::vector<Entry> entries_;
  std::vector<TrackAudioEntry> track_audio_;
  std::vector<ClipAudioEntry> clip_audio_;
  std::vector<EffectEntry> effects_;
  std::vector<GeneratorEntry> generators_;
};

class EffectParamsVersion {
 public:
  using Snapshot = std::shared_ptr<const EffectParams>;

  // 原子替换当前版本；传 nullptr 等价于「无参数」。旧快照由持有方继续保活。
  void publish(Snapshot params) {
    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(params);
  }

  Snapshot acquire() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
  }

 private:
  mutable std::mutex mutex_;
  Snapshot current_;
};

}  // namespace yacut::core
