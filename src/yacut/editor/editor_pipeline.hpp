// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// Player 会话的管线组合根：同时协调 VideoPipeline 与可选的 AudioPipeline，
// 两者各持独立的容器读取器并注册到同一个 EpochBarrier 保证代次原子刷新。

#include <memory>

#include "yacut/core/error.hpp"
#include "yacut/editor/audio_pipeline.hpp"
#include "yacut/editor/epoch_barrier.hpp"
#include "yacut/editor/video_pipeline.hpp"

namespace yacut::editor {

class EditorPipeline {
 public:
  EditorPipeline(EditorRuntime& runtime, hal::IRenderer& renderer,
                 core::IFramePresenter* preview_presenter = nullptr, bool enable_audio = false,
                 AudioPipelineConfig audio_config = {},
                 std::shared_ptr<hal::IRenderer> renderer_owner = {});
  ~EditorPipeline();

  EditorPipeline(const EditorPipeline&) = delete;
  EditorPipeline& operator=(const EditorPipeline&) = delete;

  VideoCompileResult compile(const EditorContent& content);
  void sync_metrics() noexcept;
  void abort_in_flight(bool permanent = false) noexcept;
  void shutdown() noexcept;

  // 轻量内存裁剪：清理本管线关联的特效纹理缓存与渲染器瞬态缓存池。
  void trim_caches() noexcept;

  // 消费或清除渲染层观测到的可恢复硬件故障（surface_lost / device_lost，优先级 device_lost > surface_lost）。
  core::ErrorCode consume_runtime_error() noexcept;
  void clear_runtime_error() noexcept;

  VideoPipeline& video() noexcept { return video_; }
  const VideoPipeline& video() const noexcept { return video_; }

  hal::IRenderer& renderer() noexcept { return video_.renderer(); }
  const hal::IRenderer& renderer() const noexcept { return video_.renderer(); }

  AudioPipeline* audio() noexcept { return audio_.get(); }
  const AudioPipeline* audio() const noexcept { return audio_.get(); }

  // Transport 的每次代次突变都由播放器驱动它完成一次固定阶段编排。
  EpochBarrier& barrier() noexcept { return barrier_; }

 private:
  class ObservingRenderer;

  // 声明在 video_ 之前，保证超时转交后台回收时渲染代理晚于 VideoPipeline 析构。
  std::shared_ptr<hal::IRenderer> renderer_owner_;
  std::unique_ptr<ObservingRenderer> observing_renderer_;
  EpochBarrier barrier_;
  VideoPipeline video_;
  std::unique_ptr<AudioPipeline> audio_;
};

}  // namespace yacut::editor
