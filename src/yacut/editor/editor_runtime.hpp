// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 编辑器持有的执行器绑定与共享状态（design D7）。
//
// 生命周期：编辑器拥有本结构，且必须比播放器存活更久；播放器只持有引用。

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/color_management.hpp"
#include "yacut/core/executor/inline_executor.hpp"
#include "yacut/core/executor/serial_executor.hpp"
#include "yacut/core/executor/thread_pool_executor.hpp"
#include "yacut/core/platform_profile.hpp"
#include "yacut/core/executor/timer_executor.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/effect/effect_package.hpp"
#include "yacut/hal/media_info.hpp"
#include "yacut/text/font_registry.hpp"

namespace yacut::editor {

// 文本/字幕运行时不可变快照版本源（与 EffectParamsVersion 同构，支持 L1 原子热更）。
class TextRuntimeSnapshotVersion {
 public:
  using Snapshot = std::shared_ptr<const TextRuntimeSnapshot>;

  void publish(Snapshot snap) {
    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(snap);
  }

  Snapshot acquire() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
  }

 private:
  mutable std::mutex mutex_;
  Snapshot current_;
};

struct EditorRuntime {
  explicit EditorRuntime(core::RationalFps initial_fps = core::RationalFps{30, 1})
      : fps(initial_fps) {
    assert(fps.valid());
  }
  explicit EditorRuntime(std::uint32_t initial_fps) : fps(core::RationalFps{initial_fps, 1}) {
    assert(fps.valid());
  }

  core::ThreadPoolExecutor pool;
  // 专属音频线程池：与视频重算力软解/倒放/色转物理隔离，杜绝音频预渲染被视频饿死导致欠载破音。
  core::ThreadPoolExecutor audio_pool{2, "yacut-audio"};
  // 专属预热线程池：1 线程隔离容器打开与解码器冷初始化，纳入标准 Executor 与 CancelView 治理。
  core::ThreadPoolExecutor prewarm_pool{1, "yacut-prewarm"};
  // 控制面：仅驱动线程访问 Transport，内联基底保证同步调用不跨线程。
  core::InlineExecutor control_base;
  core::SerialExecutor control{control_base};
  core::SerialExecutor render{pool};
  core::SerialExecutor present{pool};
  core::SerialExecutor token{pool};
  core::SerialExecutor audio{audio_pool};
  core::SerialExecutor audio_mix{audio_pool};
  core::SerialExecutor prewarm{prewarm_pool};
  // 预览呈现定时执行器：仅负责把到期回调投递到 present strand，不直接执行渲染。
  // 声明在 present 之后，析构时先停定时器线程再拆 present 与 pool。
  core::TimerExecutor present_timer{present, "yacut-present-tmr"};

  // 每条音频轨道独占一条解码 strand，运行在专属 audio_pool 上与视频彻底隔离。
  core::SerialExecutor& audio_track_executor(core::TrackId track) {
    auto it = audio_track_executors_.find(track);
    if (it == audio_track_executors_.end()) {
      it = audio_track_executors_
               .emplace(track, std::make_unique<core::SerialExecutor>(audio_pool))
               .first;
    }
    return *it->second;
  }
  // 当前生效帧率；仅在静默屏障期（无在途 TokenPump / 导出线程时）切换，供 Player / Exporter retarget 使用。
  core::RationalFps fps{30, 1};
  core::EffectParamsVersion params;
  // 平台能力工厂：宿主在 attach_surface 前注册硬解/渲染等平台后端，未注册时回落 FFmpeg 软解。
  core::BackendRegistry backends;
  // 宿主注入可观测性采集器（共享所有权保活，供克隆体与超时后台回收线程安全共享）；
  // VideoPipeline / AudioPipeline 编译时自动透传缓存指针 metrics。
  std::shared_ptr<core::Metrics> metrics_owner;
  core::Metrics* metrics = nullptr;
  // 解码器软上限（透传给 ClipSessionManager::soft_max_decoders，0 表示不限制；桌面端默认不限制，移动端默认 12 路）。
  std::size_t decode_session_soft_limit =
      core::memory_profile() == core::MemoryProfile::desktop ? 0U : 12U;
  // 是否优先启用 rgba16f 线性工作空间（桌面端默认 true，移动端默认 false；由 EditorConfig 解析）。
  bool prefer_float16_working_space = true;
  // 工作空间原色（BT.709 / Display P3 / BT.2020 / ACES AP1）与是否启用 HDR 线性直通（保留 >1.0 高光）。
  hal::ColorPrimaries working_primaries = hal::ColorPrimaries::bt709;
  bool working_hdr_passthrough = false;
  // 透明视频导出期间由 Exporter 置 true，通知 Compositor 以透明清屏 (0,0,0,0) 而非不透明黑底 (0,0,0,1)。
  std::atomic<bool> clear_transparent_canvas{false};
  // 显式色彩管理后端（桌面端 OCIO v2 ACES 2.0 / 外部 .ocio；移动端 BuiltinColorBackend）。
  std::shared_ptr<const core::IColorManagementBackend> color_backend;
  // .yafx 特效包线程安全注册表（跨 Player / Exporter / Grabber / clone 共享不可变快照）。
  std::shared_ptr<effect::EffectPackageRegistry> effect_packages =
      std::make_shared<effect::EffectPackageRegistry>();
  // 字体资产线程安全注册表（控制面零磁盘 IO 登记路径，prewarm 后台预加载，渲染期 Single-Flight 按需兜底）。
  std::shared_ptr<text::FontRegistry> font_registry =
      std::make_shared<text::FontRegistry>(text::FontDiscoveryMode::system_fallback);
  // 文本/字幕 L1 运行时快照原子发布通道（供 TextRenderOp / SubtitleOverlayRenderer / BoundsIndex 消费）。
  TextRuntimeSnapshotVersion text_snapshot;

  // 声明在 pool 之后：析构时先销毁各轨 strand，再销毁底层线程池。
  std::unordered_map<core::TrackId, std::unique_ptr<core::SerialExecutor>>
      audio_track_executors_;
};

}  // namespace yacut::editor
