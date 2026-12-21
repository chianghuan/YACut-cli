// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 视频渲染与输出直通管线（RenderPlan + execute_render_plan + ClipSessionManager + FrameSink）：
//
// execute(token) 直接串联三步：
//   1. CachedRenderPlanBuilder::build(spec, token.timeline_ts) 声明式生成本帧纯数据微 DAG；
//   2. core::execute_render_plan(plan, token, *evaluator_, fg_exec, metrics) 拉模式协程求值
//      （支持多 Outlet、1-to-N 扇出零重算、2/3/4 输入交叠转场、调节层、跨轨遮罩与复合片段嵌套）；
//   3. PreviewSink / ExportSink::consume(token, frame) 受 run_on 治理直通上屏或导出。
//
// 重型解码资源（MediaStreamReader / ClipDemuxer / ClipDecoder）统一由 5 态 ClipSessionManager
// 按 ClipId 懒激活、窗口预热与冷却回收，不重叠轨道零闲置资源。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "yacut/core/coroutine/task.hpp"
#include "yacut/core/error.hpp"
#include "yacut/core/runtime/export_sink.hpp"
#include "yacut/core/runtime/render_plan_executor.hpp"
#include "yacut/core/runtime/preview_sink.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/epoch_barrier.hpp"
#include "yacut/editor/render_node_evaluator.hpp"
#include "yacut/editor/subtitle_overlay_renderer.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/pipeline/clip_session_manager.hpp"

namespace yacut::hal {
class VideoSurface;
}  // namespace yacut::hal

namespace yacut::editor {

struct VideoCompileResult {
  core::Status status;
  std::vector<core::TrackId> tracks;
  std::size_t created_tracks = 0;
  std::size_t reused_tracks = 0;
  std::size_t removed_tracks = 0;

  bool ok() const noexcept { return status.ok(); }
};

class VideoPipeline final : public EpochParticipant {
 public:
  VideoPipeline(EditorRuntime& runtime, hal::IRenderer& renderer,
                core::IFramePresenter* preview_presenter = nullptr);
  ~VideoPipeline() override;

  hal::IRenderer& renderer() noexcept { return renderer_; }
  const hal::IRenderer& renderer() const noexcept { return renderer_; }

  VideoPipeline(const VideoPipeline&) = delete;
  VideoPipeline& operator=(const VideoPipeline&) = delete;

  // 更新时间线与素材表并校验源可用性；末端 Sink 与热 ClipSession 均跨 compile 保留复用。
  VideoCompileResult compile(const EditorContent& content);

  // 执行单帧：RenderPlan -> execute_render_plan -> PreviewSink/ExportSink::consume。
  // token 按值持有：本函数是协程，引用参数在挂起期只保存引用而不复制，传入临时对象即悬垂。
  core::Task<core::VideoResult> execute(core::VideoToken token);

  // 末端 Sink 原位热替换（不销毁任何热 ClipSession 与 RenderNodeEvaluator）。
  // direct_gpu_passthrough=false 且当前为 GPU 渲染器时，自动在末端套 ReadbackPresenterAdapter 回读为 cpu_buffer，
  // 并在回读时应用可选的 output_color / output_color_lut（ODT 3D LUT）。
  core::Status attach_preview_sink(
      core::IFramePresenter& presenter, bool direct_gpu_passthrough = true,
      const hal::ColorInfo& output_color =
          hal::ColorInfo{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                         hal::MatrixCoefficients::identity, hal::ColorRange::full,
                         hal::BitDepth::bit8},
      std::shared_ptr<const core::BakedColorLut3D> output_color_lut = nullptr);
  core::Status attach_export_sink(
      core::IFrameCommitter& committer,
      core::ExportSink::TransparentFrameFactory transparent_frame = {});
  void detach_sink() noexcept;

  // 可选有效渲染分辨率覆写（传 0 表示恢复草稿原始 canvas 尺寸）：
  // - 离线导出同比例降采样（如 4K 草稿导出 1080p）时按目标尺寸直接合成，省 4× 算力并保持 GPU 零拷贝硬编直通；
  // - 实时预览开启 preview_scale（如 0.5 / 0.25）时按代理尺寸合成，大幅降低 4K 多轨播放开销；
  // detach_sink() 时自动复位为 0。
  void set_render_resolution_override(std::uint32_t width, std::uint32_t height) noexcept;

  // 控制面停止请求后调用：先停 Sink、再排空关闭所有 ClipSession，可重复调用。
  void shutdown() noexcept;
  void sync_sink_metrics() noexcept;

  // 主动打断全链路在途阻塞读与预读等待（可跨线程调用）。
  void abort_in_flight(bool permanent = false) noexcept;

  core::PreviewSink* sink() const noexcept { return sink_.get(); }
  core::ExportSink* export_sink() const noexcept { return export_sink_.get(); }
  std::size_t track_count() const noexcept { return active_tracks_.size(); }
  std::uint64_t total_reader_seeks() const noexcept;
  std::uint64_t total_decoder_flushes() const noexcept;

  // 轻量判定是否需要派发前瞻预热协程：结合 80ms 节流与零目标短路，
  // 预热窗口内全为当前在播片段且无空闲会话时直接返回 false，零协程开销。
  bool should_dispatch_prewarm(std::chrono::nanoseconds playhead, int direction = 1,
                               bool keyframe_scrub_mode = false,
                               bool include_now_clips = false, double speed = 1.0) noexcept;

  // 协程化窗口预热：受 TokenContext(epoch, CancelView) 治理并在 runtime_.prewarm Strand 上执行，
  // 可由播放器驱动线程异步派发（配合 InFlightGuard）或由宿主 prepare(wait_ready=true) 直接 sync_wait。
  core::Task<core::Status> prewarm_async(core::TokenContext ctx, std::chrono::nanoseconds playhead,
                                         int direction = 1, bool keyframe_scrub_mode = false,
                                         bool include_now_clips = false, double speed = 1.0);

  pipeline::ClipSessionStats session_stats() const noexcept;
  pipeline::ClipSessionState session_state(core::ClipId clip_id) const noexcept;

  // ---- EpochParticipant -----------------------------------------------
  void quiesce(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  core::Status reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) override;
  void resume(std::uint64_t epoch) override;

  void set_scrub_hint(core::ScrubHint hint) noexcept { scrub_hint_ = hint; }

  core::Status position_sources(std::uint64_t epoch, std::chrono::nanoseconds target,
                                bool force_reposition = false);

 private:
  void rebuild_sink(
      core::ExportSink::TransparentFrameFactory export_transparent_factory = {});
  core::RenderPlan build_plan_for_token(const core::VideoToken& token);

  EditorRuntime& runtime_;
  hal::IRenderer& renderer_;
  std::unique_ptr<core::IFramePresenter> presenter_adapter_;
  core::IFramePresenter* preview_presenter_ = nullptr;
  core::IFrameCommitter* export_committer_ = nullptr;

  std::unique_ptr<RenderNodeEvaluator> evaluator_;
  std::unique_ptr<SubtitleOverlayRenderer> subtitle_renderer_;
  std::unique_ptr<core::FrameBufferPool> preview_gap_pool_;
  std::uint32_t preview_gap_w_ = 0;
  std::uint32_t preview_gap_h_ = 0;

  mutable std::mutex plan_mutex_;
  EditorContent content_snapshot_;
  core::SequenceSpecSnapshot spec_snapshot_;
  std::uint32_t render_override_width_ = 0;
  std::uint32_t render_override_height_ = 0;
  std::vector<core::TrackId> active_tracks_;
  core::CachedRenderPlanBuilder plan_builder_;

  bool prewarm_has_last_ = false;
  std::chrono::nanoseconds last_prewarm_playhead_{0};
  int last_prewarm_direction_ = 1;
  bool last_prewarm_keyframe_mode_ = false;
  std::weak_ptr<const core::SequenceSpec> last_prewarm_spec_;

  std::unique_ptr<core::PreviewSink> sink_;
  std::unique_ptr<core::ExportSink> export_sink_;
  core::ScrubHint scrub_hint_{};
  bool sink_initialized_ = false;
};

}  // namespace yacut::editor
