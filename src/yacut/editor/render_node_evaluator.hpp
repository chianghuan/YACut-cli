// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// RenderNodeEvaluator：RenderPlan 架构的真实音视频执行后端。
//
// 职责：
// 1. 实现 core::IRenderNodeEvaluator，将纯数据 RenderPlan 节点映射到真实解码、
//    动态 FrameMeta 色彩与朝向归一化、GPU/CPU 多输入转场混合与最终画布合成；
// 2. 内置 5 态 ClipSessionManager（cold / warm_l0 / warm_l1 / active / cooldown），
//    按 ClipId 隔离解码会话（彻底消除同源交叠转场的 seek 抖动），并在同源硬切时
//    零重开原地过户 cooldown 会话；
// 3. 提供 Dry-Run 前瞻预热入口 prewarm_dry_run()：用同一纯函数 build_render_plan()
//    探测未来窗口内的全部 ClipDecodeOp，穿透嵌套复合片段与交叠转场；
// 4. 平台无关实现（零 OS SDK / Vulkan / Metal 头文件），同时支持 Vulkan/Metal
//    native_texture 零回读与 CPU SIMD 兜底。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "yacut/core/runtime/cancel_view.hpp"
#include "yacut/core/runtime/render_plan_executor.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/pipeline/clip_session_manager.hpp"

namespace yacut::editor {

struct RenderNodeEvaluatorConfig {
  pipeline::ClipSessionManagerConfig session_config{};
  // 常速（1x）前瞻预热窗口（默认 1 秒）；倍速预览时按 |speed| 线性放大至 max_prewarm_lookahead。
  std::chrono::milliseconds prewarm_lookahead{1000};
  std::chrono::milliseconds max_prewarm_lookahead{4000};
};

class RenderNodeEvaluator final : public core::IRenderNodeEvaluator {
 public:
  RenderNodeEvaluator(EditorRuntime& runtime, hal::IRenderer& renderer,
                      RenderNodeEvaluatorConfig config = {});
  ~RenderNodeEvaluator() override;

  RenderNodeEvaluator(const RenderNodeEvaluator&) = delete;
  RenderNodeEvaluator& operator=(const RenderNodeEvaluator&) = delete;

  // 更新当前草稿素材表（用于解析 AssetId -> 文件路径）；轻量操作，不触发重资源打开。
  void set_assets(std::unordered_map<core::AssetId, AssetEntry> sources);

  // 更新当前草稿 AssetId -> .yafx 特效包引用绑定（逻辑 package_id 或本地路径）。
  void set_effect_package_bindings(const EffectPackageBindingTable& bindings);

  // 更新当前草稿 AssetId -> 厂商 IDT .cube 3D LUT 绑定表。
  void set_asset_idts(const AssetIdtTable& idts);

  // 按当前草稿有效视频轨道数动态按比例调节非活跃 cooldown 槽数上限。
  void set_track_count(std::size_t track_count) noexcept;

  // ---- core::IRenderNodeEvaluator --------------------------------------
  core::Executor& executor_for(const core::RenderNode& node) noexcept override;
  core::Task<core::NodeOutputs> evaluate(const core::RenderNode& node,
                                         const std::vector<core::EvaluatedInput>& inputs,
                                         const core::VideoToken& token) override;

  // 区间前瞻预热：消费完整 SequenceSpec（含时间线、转场附加素材与复合片段），支持 CancelView 取消。
  void prewarm_window(const core::SequenceSpec& spec, core::Timestamp playhead, int direction = 1,
                      bool keyframe_scrub_mode = false, bool include_now_clips = false,
                      core::CancelView cancel = {}, std::uint64_t epoch = 0, double speed = 1.0);
  void prewarm_window(const core::Timeline& timeline, core::Timestamp playhead, int direction = 1,
                      bool keyframe_scrub_mode = false, bool include_now_clips = false,
                      core::CancelView cancel = {}, std::uint64_t epoch = 0, double speed = 1.0);

  // 轻量判定当前位置是否存在待预热目标或待回收空闲会话；返回 false 时调用方可直接短路免切线程。
  bool needs_prewarm_work(const core::SequenceSpec& spec, core::Timestamp playhead,
                          int direction = 1, bool keyframe_scrub_mode = false,
                          bool include_now_clips = false, double speed = 1.0) const noexcept;
  bool needs_prewarm_work(const core::Timeline& timeline, core::Timestamp playhead,
                          int direction = 1, bool keyframe_scrub_mode = false,
                          bool include_now_clips = false, double speed = 1.0) const noexcept;

  // 兼容旧单测入口：转发至 prewarm_window()。
  void prewarm_dry_run(const core::SequenceSpec& spec, core::Timestamp playhead, int direction = 1,
                       bool keyframe_scrub_mode = false, bool include_now_clips = false);

  // ---- EpochBarrier / 播放控制面协同 ------------------------------------
  void abort_in_flight(bool permanent = false) noexcept;
  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target);
  core::Status position_sources(const EditorContent& content, std::uint64_t epoch,
                                std::chrono::nanoseconds target, const core::ScrubHint& hint,
                                bool force_reposition = false);
  core::Status reset_local(const EditorContent& content, std::uint64_t epoch,
                           std::chrono::nanoseconds target);
  void resume(std::uint64_t epoch);

  std::uint64_t total_reader_seeks() const noexcept;
  std::uint64_t total_decoder_flushes() const noexcept;

  // 主动回收过期 cooldown、按匹配谓词保留会话或清空全部空闲会话。
  std::size_t gc_expired() noexcept;
  void clear_idle() noexcept;
  void retain_and_rebind_sessions(
      const std::function<std::optional<core::AssetId>(core::ClipId, core::AssetId)>&
          rebind) noexcept;
  void clear_image_cache() noexcept;
  void shutdown() noexcept;

  pipeline::ClipSessionState session_state(core::ClipId clip_id) const noexcept;
  pipeline::ClipSessionStats session_stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::editor
