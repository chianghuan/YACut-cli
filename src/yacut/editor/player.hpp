// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 播放器：编辑器的薄播控面板（design D4/D7/D8/D9）。
//
// 草稿加载 / 更新、图装配、播放器生命周期全部由 YACutEditor 负责；本类只
// 暴露播控命令与只读快照，宿主经 `editor.player()` 取用。
// 播控方法同步返回：内部把命令交给驱动线程执行并等待结果。
// 线程契约（Thread-Compatible / 外部串行同步）：YACutEditor / YACutPlayer 不支持多线程并发访问，
// 但允许经外部同步屏障或互斥锁在不同线程间串行调用或移交所有权；
// 不得从呈现回调、ProgressCallback 或控制执行器内反调，否则可能自等待或与外部锁形成 ABBA 死锁。

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"
#include "yacut/core/runtime/rational_fps.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/runtime/transport.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/core/present_geometry.hpp"

namespace yacut::hal {
class IAudioOutput;
class VideoSurface;
}  // namespace yacut::hal

namespace yacut::editor {

struct EditorRuntime;
class YACutEditor;
class EditorPipeline;

enum class RuntimeEventKind : std::uint8_t {
  surface_lost = 0,       // 需宿主提供新 Surface 调用 replace_surface / resume_player
  device_lost,            // GPU 设备丢失，引擎已或需重建渲染管线
  audio_fallback_silent,  // 音频设备不可用已平滑降级为墙钟静音
  audio_recovered,        // 音频设备重连成功
  export_suspended,       // 导出已安全停靠在断点（可回前台续导）
};

struct RuntimeEvent {
  RuntimeEventKind kind = RuntimeEventKind::surface_lost;
  core::Status status{};
};

using RuntimeEventCallback = std::function<void(const RuntimeEvent&)>;

// 预览目标配置：fps 为空时沿用 EditorConfig::fps（默认 30/1），设置时可按需覆写本次预览帧率。
struct PlayerConfig {
  std::optional<core::RationalFps> fps = std::nullopt;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  // 预览渲染倍率（(0, 1]，如 1.0 全分辨率 / 0.5 半分辨率 / 0.25 四分之一分辨率）；
  // 小于 1.0 时在播放期间按等比偶数缩放后的有效分辨率合成并驱动上游素材降采样，大幅省 4K 多轨资源。
  float preview_scale = 1.0F;
  // true（默认）：声卡缺失或音频设备打开/启动失败时自动降级为纯墙钟静音播放，不阻断画面预览；
  // false：音频设备打开失败时显式返回错误码。
  bool allow_silent_audio_fallback = true;
};

// Scrub 拖动精度策略。
enum class ScrubAccuracy : std::uint8_t {
  auto_velocity = 0,  // 慢拖/同 GOP 顺序续解精确帧；快拖大跨度自动切 keyframe 粗定位
  exact,              // 强制精确帧解码（受单帧解码预算保护）
  keyframe,           // 仅解码目标前最近关键帧（最快）
};

struct ScrubOptions {
  ScrubAccuracy accuracy = ScrubAccuracy::auto_velocity;
};

// 显式预热选项：播放器在激活（attach_surface）及草稿重建时已自动在 `EditorRuntime::prewarm`
// Strand 上非阻塞预热当前播头首拍（不占用主线程时间）；宿主也可按需对其它目标位置主动预热。
//  - position：预热基准时刻；未指定时默认使用当前播放头位置；
//  - wait_ready：默认 false（向预热 Strand 异步投递后立即返回，不阻塞主线程）；
//    true 时同步等待该次预热完成（仅用于需要强同步就绪点的场景）。
struct PrepareOptions {
  std::optional<std::chrono::nanoseconds> position = std::nullopt;
  bool wait_ready = false;
};

class YACUT_API YACutPlayer {
 public:
  // 预览进度回调：在状态或播头变化时于内部锁外去重推送；自然播到片尾保证发出 progress == 1.0。
  using ProgressCallback = std::function<void(const core::TransportSnapshot&)>;

  ~YACutPlayer();

  YACutPlayer(const YACutPlayer&) = delete;
  YACutPlayer& operator=(const YACutPlayer&) = delete;

  core::Status prepare(PrepareOptions options = {});
  core::Status play();
  core::Status pause();
  core::Status seek(std::chrono::nanoseconds position);
  core::Status stop();
  core::Status set_loop(bool enabled);
  // 预览播放倍速（合法范围 [0.25, 4.0]，默认 1.0）；支持播放中无缝切换并保持当前播头不跳变。
  core::Status set_speed(double speed);

  // 连续拖动（Scrub）会话：与播放态完全正交，引擎不记录也不自动恢复播放态。
  //  - begin_scrub()：停播放泵与音频输出，进入 Scrub 会话态（重复调用幂等）。
  //  - scrub_to()：非阻塞 O(1)，高频调用自动合并为最新目标，由驱动线程按 ScrubPlanner 调度解码。
  //  - end_scrub()：退出 Scrub 会话，对最终落点执行一次 exact 精确定帧并停在暂停态。
  core::Status begin_scrub();
  core::Status scrub_to(std::chrono::nanoseconds position, ScrubOptions options = {});
  core::Status end_scrub(std::optional<std::chrono::nanoseconds> final_position = std::nullopt);

  // 音量与静音控制：影响后续 AudioRequest 的混音增益，不改变播放状态或代次。
  core::Status set_volume(float volume);
  core::Status set_mute(bool mute);

  // 注册或清除进度回调（在内部锁外去重触发，播到片尾自然结束保证发出 progress == 1.0）。
  void set_progress_callback(ProgressCallback callback);

  // 最近一次发布的状态快照（播放头/速率/代次/状态/总时长/归一化进度）；由宿主线程读取（非激活态返回冻结快照，永不悬空）。
  core::TransportSnapshot snapshot() const;
  bool loop_enabled() const noexcept;
  std::chrono::nanoseconds duration() const noexcept;
  bool active() const noexcept;
  // 当前预览会话是否因声卡缺失或设备打开/启动失败而自动降级为静音播放。
  bool silent_audio_fallback() const noexcept;

 private:
  friend class YACutEditor;

  class Impl;
  YACutPlayer();
  explicit YACutPlayer(std::unique_ptr<Impl> impl);

  // 由编辑器在附着/切回预览时激活：复用共享管线并启动驱动线程，自动恢复门面持久参数与回调。
  // direct_gpu_passthrough=false 且底层为 GPU 渲染器时，预览汇点自动经 IGpuContext::readback() 回读为 cpu_buffer。
  core::Status activate(std::shared_ptr<EditorRuntime> runtime,
                        std::shared_ptr<hal::VideoSurface> surface, EditorContent content,
                        std::shared_ptr<EditorPipeline> shared_pipeline,
                        std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                        std::chrono::milliseconds drain_timeout = std::chrono::milliseconds{2000},
                        std::chrono::milliseconds refresh_timeout = std::chrono::milliseconds{2000},
                        bool direct_gpu_passthrough = true,
                        bool allow_silent_audio_fallback = true);

  // 由编辑器在停止态下按新草稿增量重建；新 EffectParams 会在管线编译成功后、
  // 触发首帧同步与预热前原子发布，失败时保持旧内容与旧参数不变。
  core::Status rebuild(EditorContent content, core::EffectParamsVersion::Snapshot params = {});

  // 由编辑器在纯 L1 参数热更后调用：非播放态下以当前播头重绘一帧上屏（不重建管线、不 flush 解码器）；
  // 播放中或 Scrub 会话中为无操作直接返回成功（下一拍自动读取新 EffectParamsVersion）。
  core::Status refresh_current_frame();

  // 由编辑器在 detach_target / retarget / detach_surface 时调用；
  // preserve_shared_pipeline=true 时仅卸下预览 Sink 与外部设备，保留热 Reader/Decoder 管线供导出复用。
  core::Status shutdown(bool preserve_shared_pipeline = false);

  void set_runtime_event_callback(RuntimeEventCallback callback);
  bool paused_by_runtime_error() const noexcept;

  std::unique_ptr<Impl> impl_;
  core::TransportSnapshot frozen_snapshot_{};
  std::chrono::nanoseconds frozen_duration_{0};
  ProgressCallback saved_progress_callback_;
  RuntimeEventCallback saved_runtime_event_callback_;
  float saved_volume_ = 1.0F;
  bool saved_muted_ = false;
  bool saved_loop_ = false;
  double saved_speed_ = 1.0;
};

}  // namespace yacut::editor
