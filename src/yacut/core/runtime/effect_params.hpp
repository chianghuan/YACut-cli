// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Effect 参数版本（design D8/D9）：
//
// - EffectParams 以 (track, clip) 为键，保存片段的渲染期参数曲线（AnimTrack<double>）；
//   几何沿用 LayerTransform 的像素制约定（scale = 目标像素 / 源像素，translate = 目标像素）。
// - EffectParamsVersion 是控制面持有、RenderPlan 构建器每拍取用一次的版本源。未发布或
//   发布 nullptr 表示「全部片段使用单位变换」。
// - RenderPlan 在每帧按 clip 局部时间 eval() 求值后将静态 LayerTransform 固化进节点，
//   下游算子与 GPU/CPU 渲染器无感知关键帧。

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/runtime/request.hpp"  // TrackId / ClipId

namespace yacut::core {

// 每帧求值后的静态图层变换参数：默认恒等；像素制语义。
struct LayerTransform {
  double scale_x = 1.0;
  double scale_y = 1.0;
  double translate_x = 0.0;
  double translate_y = 0.0;

  bool operator==(const LayerTransform&) const noexcept = default;
};

// 可关键帧动画化的图层变换曲线（像素制；静态常量时零堆分配）。
struct AnimatedLayerTransform {
  AnimTrack<double> scale_x{1.0};
  AnimTrack<double> scale_y{1.0};
  AnimTrack<double> translate_x{0.0};
  AnimTrack<double> translate_y{0.0};

  static AnimatedLayerTransform from_static(const LayerTransform& lt) {
    return AnimatedLayerTransform{lt.scale_x, lt.scale_y, lt.translate_x, lt.translate_y};
  }

  bool is_constant() const noexcept {
    return scale_x.is_constant() && scale_y.is_constant() && translate_x.is_constant() &&
           translate_y.is_constant();
  }

  LayerTransform eval(double local_ms) const noexcept {
    return LayerTransform{
        scale_x.eval(local_ms),
        scale_y.eval(local_ms),
        translate_x.eval(local_ms),
        translate_y.eval(local_ms),
    };
  }

  bool operator==(const AnimatedLayerTransform&) const noexcept = default;
};

class EffectParams {
 public:
  struct Entry {
    TrackId track = 0;
    ClipId clip = 0;
    AnimatedLayerTransform animated;
    LayerTransform static_cache{};
  };

  // 组装期填充曲线；发布后不得再通过共享指针修改。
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

  // 静态常量便捷重载（保持既有调用方与单测兼容）。
  void set(TrackId track, ClipId clip, LayerTransform transform) {
    set(track, clip, AnimatedLayerTransform::from_static(transform));
  }

  // 按 clip 局部毫秒数求值当前帧变换；未覆盖的键返回 std::nullopt。
  std::optional<LayerTransform> eval(TrackId track, ClipId clip,
                                     double local_ms) const noexcept {
    for (const Entry& entry : entries_) {
      if (entry.track == track && entry.clip == clip) {
        return entry.animated.eval(local_ms);
      }
    }
    return std::nullopt;
  }

  // 静态查询（返回 t=0 处缓存值，适合静态变换检查）。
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

  std::size_t size() const noexcept { return entries_.size(); }

 private:
  std::vector<Entry> entries_;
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
