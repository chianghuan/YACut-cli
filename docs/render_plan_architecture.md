# YACut 视频渲染图架构（RenderPlan + render_plan_executor + ClipSessionManager）

本文说明 YACut 视频引擎的核心架构：**每帧声明式微 DAG（`RenderPlan`）+ Pull-Based 协程求值器（`execute_render_plan`）+ 协程治理组合子（`run_on`）+ 5 态独立解码会话池（`ClipSessionManager` + `RealClipDecodeSession` + `ClipDecoder`）**，以及其正交抽象边界、线程亲和性、工作色彩空间与运行时契约。

相关文档：
- 协程与执行器基础：[coroutine_executor.md](coroutine_executor.md)
- 时间线查询与选帧：[timeline.md](timeline.md)
- 拖动式 Scrub 优化与同 GOP 续解：[scrub.md](scrub.md)
- 音频管线与音视频双管线协同：[audio_video_pipeline.md](audio_video_pipeline.md)
- 工作色彩空间与 OpenColorIO / ACES 2.0：[color_management.md](color_management.md)
- 当前实现边界与已知问题：[known_issues_2026-12-17.md](known_issues_2026-12-17.md)

核心源码：
- 声明式微图与执行器：[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp) / [render_plan.cpp](../src/yacut/core/runtime/render_plan.cpp)、[render_plan_executor.hpp](../src/yacut/core/runtime/render_plan_executor.hpp) / [render_plan_executor.cpp](../src/yacut/core/runtime/render_plan_executor.cpp)
- 协程治理与执行状态：[run_on.hpp](../src/yacut/core/runtime/run_on.hpp)、[exec_result.hpp](../src/yacut/core/runtime/exec_result.hpp)
- 解码会话池与解码器：[clip_session_manager.hpp](../src/yacut/pipeline/clip_session_manager.hpp) / [clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp)、[clip_decoder.hpp](../src/yacut/pipeline/clip_decoder.hpp) / [clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)、[clip_decode_session.hpp](../src/yacut/editor/clip_decode_session.hpp) / [clip_decode_session.cpp](../src/yacut/editor/clip_decode_session.cpp)
- 编辑器求值器与视频管线：[render_node_evaluator.hpp](../src/yacut/editor/render_node_evaluator.hpp) / [render_node_evaluator.cpp](../src/yacut/editor/render_node_evaluator.cpp)、[video_pipeline.hpp](../src/yacut/editor/video_pipeline.hpp) / [video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)、[editor_runtime.hpp](../src/yacut/editor/editor_runtime.hpp)
- 渲染算子实现（`src/yacut/editor/ops/`）：[ops.hpp](../src/yacut/editor/ops/ops.hpp)、[op_context.cpp](../src/yacut/editor/ops/op_context.cpp)、[clip_decode_op.cpp](../src/yacut/editor/ops/clip_decode_op.cpp)、[image_load_op.cpp](../src/yacut/editor/ops/image_load_op.cpp)、[color_normalize_op.cpp](../src/yacut/editor/ops/color_normalize_op.cpp)、[effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp)、[transition_op.cpp](../src/yacut/editor/ops/transition_op.cpp)、[compositor_op.cpp](../src/yacut/editor/ops/compositor_op.cpp)

> **实现边界（2026-12-18）**：`RenderPlan` IR 已全量升级为不可变快照共享所有权（`SequenceSpecSnapshot = std::shared_ptr<const SequenceSpec>`、`SequenceSpec::timeline = std::shared_ptr<const Timeline>`，快变 `EffectParams` 每帧独立传入），并已端到端接通 `track.transitions[]` → `TrackModifierSpec::transitions`（`TransitionBindingSpec`）→ `TransitionOp`（`.yafx` 单/多 Pass 自定义 Shader GPU 渲染、Lua 5.4.7 纯函数沙箱 `LuaEffectParamEvaluator`、每 Shader 独立布局 `shaders{}`、Phase 5 Multi-Pass `"rt_*"` 临时 RT 乒乓与早释放、`builtin:*` 条件短路、`bypass` 硬切与 `cross_dissolve` 降级）、`clip.effects[]` → `EffectOp`（`eval_effect` 通过 `execute_yafx_package()` 实装，见 [effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp)）以及 `ClipDecodeOp::overflow_policy`（`transparent`/`freeze_edge`/`loop`）。当前 `MaskApplyOp`、调节层（`is_adjustment_layer`）、跨轨遮罩（`matte_source_track`）与复合片段（`SequenceSpec::compound_clips`）仍为 IR 预留能力，尚未开放草稿入口；算子层仅 `MaskApplyOp`（`eval_mask_apply`）仍为单输入透传占位（[effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp)）。下文的“支持”指 IR / 单测层或已落地的算子能力。

---

## 1. 设计动机：非编场景的四类结构性需求

复杂非编工程要求渲染拓扑本身随时间变化，这带来四个必须正面解决的结构性需求：

1. **资源生命周期与拓扑解耦**：时间上互不重叠的轨道不应在未命中时也持有常驻资源；只有当前与临近播放头的片段才需要真实解码会话。
2. **多输入算子必须一等公民化**：同轨交叠转场（2 输入）、Luma/Mask 转场（3 输入）、多画面拼接转场（4 输入）都要求每个参与片段**独立完成解码与色彩归一化**后再汇入转场算子，因此拓扑必须允许任意扇入扇出，而非固定单输出口。
3. **跨轨依赖边随播放头动态变化**：调节层（Adjustment Layer，收口下方已合成结果再输出）、跨轨遮罩（Track Matte，1-to-N 扇出共享同一帧）、复合片段嵌套（Compound Clip 递归求值）的依赖关系只在给定 `pts` 上成立。以上三类目前属于 IR 预留能力，尚未接入草稿入口。
4. **异源同轨无缝切换**：同一条轨道相邻片段可能分辨率、像素格式（如 `NV12`、`P010`、`YUV422P`、`YUV444P`）、色域/HDR 与朝向都不同，管线不能在构建期绑定固定分辨率与像素格式。

为此，架构将**帧拓扑表达（无状态纯数据）**、**协程执行治理（组合子）**与**重型解码资源生命周期（有状态会话池）**彻底正交拆离。

---

## 2. 四块正交抽象与总览

```mermaid
flowchart LR
  subgraph Control["控制面 / 每帧入口 (editor::VideoPipeline::execute)"]
    direction LR
    T["VideoToken (timeline_ts, epoch, cancel)"]
    RP["1. CachedRenderPlanBuilder\n纯数据微 DAG (RenderPlan)"]
    FG["2. execute_render_plan()\nPull-Based 协程求值器\nO(1) NodeEvalSlot 帧内共享"]
    SK["3. PreviewSink / ExportSink\nconsume() 受 run_on 治理\n(非直通 Surface 套 ReadbackPresenterAdapter)"]
    T --> RP --> FG --> SK
  end

  subgraph Backend["有状态执行后端 (RenderNodeEvaluator + OpContext)"]
    direction TB
    CSM["ClipSessionManager (5 态)\ncold / warm_l0 / warm_l1 / active / cooldown\n按 ClipId 隔离 · 软上限 0(桌面)/12(移动) · LRU+TTL"]
    CD["RealClipDecodeSession\nMediaStreamReader + ClipDemuxer + ClipDecoder"]
    IMG["ImageLoadOp + 有界 LRU 缓存\n平台解码 / SVG / Lottie / FFmpeg"]
    GPU["GPU / CPU 算子\nColorNormalize / Effect / Transition / MaskApply / Compositor"]
    CSM --> CD
  end

  FG -->|"ClipDecodeOp → clip_decode_exec(clip_id)"| CSM
  FG -->|"ImageLoadOp → clip_io_exec(clip_id)"| IMG
  FG -->|"其余算子 → IGpuContext::executor() / runtime.render"| GPU
```

### 2.1 抽象一：`RenderPlan` / `RenderOp`（纯数据微 DAG）

`RenderPlan`（[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp)）是**不持有解码器、文件句柄或显存等重资源，可拷贝、可打印**的纯值类型（核心层零 OS SDK / FFmpeg / HAL 头文件依赖）：

- 节点由紧凑数组 `std::vector<RenderNode>` 存储，`NodeId`（`std::uint32_t`，无效值 `kInvalidNodeId`）即数组下标（`O(1)` 索引），`validate_render_plan()` 强制校验严格拓扑序（所有上游 `in.node < node.id`）与端口不越界；
- 节点间依赖通过 `PortRef{NodeId node, PortIndex port}`（`PortIndex = std::uint8_t`）显式连接，天然支持**多输出口（Multi-Outlet，`output_count >= 1`）**与**任意 1-to-N 扇出**；
- 算子集合 `RenderOp` 为闭合 `std::variant`（7 个算子）：
  - `ClipDecodeOp`：单个视频片段在指定 `source_ts` 的解码求值（携带 `clip_id / track_id / asset_id / layer / source_ts / source_in / source_out / speed / reversed / is_overlap_transition / overflow_policy`）；
  - `ImageLoadOp`：静态图片源加载（携带 `clip_id / track_id / asset_id / layer`）；
  - `ColorNormalizeOp`：解码包/图片包上传、色彩与色域归一化、方向与 SAR 校正（每帧读取动态 `DynamicDecodedPacket`，不依赖建图期尺寸；另携带建图期静态分桶上限 `max_output_width` / `max_output_height`，`0` 表示不限制、保持原生分辨率）；
  - `EffectOp`：片段级或调节层效果（`eval_effect` 已在 [effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp) 通过共享的 `execute_yafx_package()` 实装单/多 Pass GPU `.yafx` 滤镜链；调节层入口待草稿开放）；
  - `TransitionOp`：多输入交叠转场节点（携带 `mode`、`progress`、`track_id`、`canvas_width`、`canvas_height`、`instance_id`、`package_asset_id`、`bypass`、`duration_sec` 与每帧求值定值 `evaluated_args`；由 `TrackModifierSpec::transitions` 按 `(from_clip, to_clip)` 精确匹配 `TransitionBindingSpec`，未命中时回退 `transition_mode` / `"cross_dissolve"`；每个输入各自先完成 `ColorNormalizeOp` 与单片段滤镜，运行期支持 `.yafx` GPU 自定义 Shader、`bypass` 硬切与 `dissolve` 降级）；
  - `MaskApplyOp`：跨轨遮罩合成（`struct MaskApplyOp { bool invert = false; }`，IR 预留；当前在 [effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp) 的 `eval_mask_apply` 中仍为单输入透传占位）；
  - `CompositorOp`：多图层最终合成（携带 `canvas_width / canvas_height` 与按 `layer / track / clip` 稳定排序的 `std::vector<CompositorLayerDesc> layers`，每层含 `LayerTransform`、`opacity`、`LayerCrop` 与 `blend_mode`）。
- **区间模板缓存（`CachedRenderPlanBuilder`）**（[render_plan.cpp](../src/yacut/core/runtime/render_plan.cpp)）：
  - `PlanCompiler` 会把相邻切点/转场边界之间的不变拓扑区间记入 `RenderPlan::valid_start` / `valid_end`；
  - 复用条件：`has_cache_ && !cached_has_compound_ && locked && locked == spec && spec->compound_clips.empty() && pts >= valid_start && pts < valid_end`（以 `std::weak_ptr<const SequenceSpec>` 识别不可变快照同代复用，彻底消除裸指针悬空与 ABA 地址复用）；
  - 命中时拷贝纯净模板（不烘焙旧帧参数）并原地刷新：`timeline_ts`、各 `ClipDecodeOp::source_ts`（`warp(clip, pts)`）、各 `TransitionOp::progress` / `bypass` / `evaluated_args`（按 `effect_params->eval_effect(instance_id, progress)` 求值并保持 `instance_id` / `package_asset_id` / `duration_sec` 不变）、各 `EffectOp::local_ts`（单片段滤镜用 `warp(clip, pts)`，调节层滤镜用 `pts`），以及从 `effect_params` 刷新 `CompositorOp::layers[*]`（`transform` / `opacity` / `crop`）；
  - 当 `!spec.compound_clips.empty()` 时**主动绕过缓存**（`has_cache_ = false`），每次完整重新编译。
- **Dry-Run 目标提取与诊断**：`extract_decode_targets(const RenderPlan&)` 零副作用提取 `RenderPlan` 中的全部 `ClipDecodeOp`（供 Dry-Run 与单测使用）；`dump_render_plan()` 输出可读微图文本用于日志排查。

### 2.2 抽象二：`render_plan_executor`（Pull-Based 协程求值器）

`execute_render_plan()`（[render_plan_executor.hpp](../src/yacut/core/runtime/render_plan_executor.hpp) / [render_plan_executor.cpp](../src/yacut/core/runtime/render_plan_executor.cpp)）负责把纯数据 `RenderPlan` 落到多执行器协程并发执行：

- **入口校验与追踪**：依次检查 `token.cancelled()`（返回 `cancelled`）、`plan.empty()`（返回 `no_material`）与 `validate_render_plan(plan)`（失败返回 `failed(ExecError::invalid_state)`）；设置环境变量 `YACUT_TRACE_PTS=1` 可打印每条 token 的请求与对账时序。
- **帧内 `O(1)` 共享槽（`std::vector<NodeEvalSlot>`）**：每个 `NodeEvalSlot` 具备 `idle` / `in_flight` / `done` 三态。当多个下游节点（如主画面与遮罩源、或多输入转场与画中画）并发拉取同一 `NodeId` 时，首达协程将槽位状态置为 `in_flight` 并执行一次算子，其余协程挂起在 `SlotWaitAwaiter` 上；完成后置为 `done` 并唤醒全部等待者（无论成功/失败/取消均必唤醒），以引用计数共享同一份 `NodeOutputs::ports[port]`（不复制像素数据）。
- **并发上游拉取与跨执行器调度**：
  - 单输入节点通过 `await_on(target_exec, eval_port(...))` 拉取；多输入节点通过 `when_all_on(target_exec, upstream_tasks)` 并发拉取全部上游并自动汇聚回目标执行器；
  - 每个节点通过 `IRenderNodeEvaluator::executor_for(node)` 声明归属执行器，再经 `core::run_on<NodeOutputs>()` 执行算子并记录对应指标（`render.decode` / `render.image` / `render.text` / `render.color` / `render.effect` / `render.transition` / `render.mask` / `render.compose`）。
- **线程亲和性（`RenderNodeEvaluator::executor_for`）**：
  - `ClipDecodeOp` → `OpContext::clip_decode_exec(clip_id)`（按 `ClipId` 隔离的 `SerialExecutor`，底层运行在 `EditorRuntime::pool`）；
  - `ImageLoadOp` → `OpContext::clip_io_exec(clip_id)`（按 `ClipId` 隔离的 IO `SerialExecutor`，避免图片解码阻塞 GPU/渲染 strand）；
  - `ColorNormalizeOp` / `EffectOp` / `TransitionOp` / `MaskApplyOp` / `CompositorOp` → `OpContext::gpu_or_render_exec()`：存在 GPU 色转渲染器（`renderer.color_convert_renderer() != nullptr`）时返回 **`renderer.context().executor()`**（即 `IGpuContext::executor()`），纯 CPU 路径回落到 `EditorRuntime::render` strand。
- **帧末回收**：单帧求值返回后，`FrameEvalContext` 及局部共享槽整体析构，所有中间 `FrameRef` 引用计数归零并还回缓冲池。

### 2.3 抽象三：`run_on` 协程治理组合子

协程执行治理被抽离为独立模板组合子 `core::run_on<Result>()`（[run_on.hpp](../src/yacut/core/runtime/run_on.hpp)），非协程薄转发立即按值提取轻量 POD `TokenContext` 与移动保存 `fn`，避免挂起后悬垂引用。它统一提供六道保障：

1. 切线程前第 1 道硬取消门（`context.cancelled()` 零开销短路）；
2. `co_await schedule_on(executor)`（已在目标执行器上时零开销直通）；
3. 排队醒来后第 2 道硬取消门；
4. `PhaseTimer` 自动向 `Metrics` 采集 `WaitPhase::wall` 耗时（未挂载 `Metrics` 时零时钟开销）；
5. `co_await await_on(executor, fn())`（内部异步 IO 飘线程后自动兜底拉回目标执行器）；
6. 出站前第 3 道硬取消门（防止旧代次结果泄露）。

`execute_render_plan()`、`ClipDecoder::decode()`、`PreviewSink::consume()`、`ExportSink::consume()` 以及音频侧的 `AudioTrackDecoder`、`AudioMixer`、`RealtimeAudioSink` / `OfflineAudioSink` 全部统一复用 `run_on`。

### 2.4 抽象四：`VideoPipeline` + `ClipSessionManager` + `RealClipDecodeSession` + `FrameSink`

- **`RealClipDecodeSession` 与 `ClipDecoder`**（[clip_decode_session.hpp](../src/yacut/editor/clip_decode_session.hpp)、[clip_decoder.hpp](../src/yacut/pipeline/clip_decoder.hpp)）：`RealClipDecodeSession` 实现 `IClipDecodeSession`，按 `ClipId` 独占 `io_exec_` 与 `decode_exec_`，组合 `MediaStreamReader` + `SessionPacketSource` + `ClipDemuxer` + `ClipDecoder`（以及 Lottie 矢量动画分支 `LottieAnimationDecoder`），并通过 `SourceProbeCache` 对同一文件路径只做一次像素格式/VUI/首选后端探测。`ClipDecoder` 内部经 `core::run_on` + `ExecutionLock` 保留跨 token 解码器复用、同 GOP 免 flush 续解、倒放 GOP 回退与有界缓存、Scrub 关键帧模式与前跳策略。
- **`FrameSink` 直通与原位热替换**：`VideoPipeline::attach_preview_sink(presenter, direct_gpu_passthrough)` 支持末端 Sink 原位热替换而不销毁热会话；当 `direct_gpu_passthrough == false` 且当前使用 GPU 渲染器时，自动在呈现边界套入 `ReadbackPresenterAdapter`，经 `IGpuContext::readback()` 回读为 `cpu_buffer` `BGRA8` 后交给底层 presenter。导出路径通过 `attach_export_sink()` 挂载 `ExportSink`。
- **`editor::VideoPipeline::execute(token)`**（[video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)）：直通三步完成一整帧：
  1. `build_plan_for_token(token)`（获取 `runtime_.params` 快照并经 `CachedRenderPlanBuilder` 构建 `RenderPlan`）；
  2. 选择 `fg_exec`（`renderer_.color_convert_renderer() != nullptr ? renderer_.context().executor() : runtime_.render`），执行 `co_await core::execute_render_plan(plan, token, *evaluator_, fg_exec, runtime_.metrics)`；
  3. `co_await sink_->consume(token, std::move(frame))`（或 `export_sink_->consume`）。
- **增量 `compile(content)`**：轻量校验素材文件存在性（不提前开解码器），统计 `created / reused / removed` 轨道数，递增 `spec_version_` 并失效 `plan_builder_`，调用 `evaluator_->retain_and_rebind_sessions()` 按 `(clip_id, path)` 保留热会话并重绑新 `AssetId`、清理静态图缓存，并按有效视频轨道数更新空闲 `cooldown` 槽数上限。

---

## 3. 5 态解码会话池与前瞻预热治理（`ClipSessionManager` + `prewarm` Strand）

`ClipSessionManager`（[clip_session_manager.hpp](../src/yacut/pipeline/clip_session_manager.hpp) / [clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp)）独立于渲染拓扑，按 `ClipId` 管理所有重型解码会话，并通过 `opening_clips` + `open_cv` 防止同一 `ClipId` 并发重复开容器/升级，草稿替换或 `clear_idle()` 时递增 `generation` 防止在途预热污染新代次：

```mermaid
stateDiagram-v2
  [*] --> cold : 初始 / 已被回收
  cold --> warm_l0 : 预热窗命中远距交叠转场或预算已满降级 (仅开容器)
  warm_l0 --> warm_l1 : 进入必达窗或满足预算 (configure_decoder)
  cold --> warm_l1 : 预热窗命中普通未来片段 (开容器 + 配置解码器)
  cold --> active : 本帧直接拉取 (冷启动同步提升)
  warm_l0 --> active : 本帧拉取 (复用容器并补配解码器)
  warm_l1 --> active : 本帧拉取 (零冷启直接命中)
  active --> cooldown : ActiveGuard 释放且 in_flight 归零
  cooldown --> active : 下一帧继续命中 / 同源硬切原地 Handoff
  cooldown --> cold : TTL 到期 / 超闲置上限 / 超软上限 LRU 强收
  warm_l1 --> cold : 播放头越过(过站回收) / 超软上限按最远淘汰
  warm_l0 --> cold : 播放头越过(过站回收) / 显式清理
```

### 3.1 会话池与预热窗口关键参数

| 维度 | 当前实现 |
| --- | --- |
| 会话主键与同源过户 | **按 `ClipId` 隔离**，同源交叠转场自然拥有两个独立热会话；未命中 `ClipId` 时若存在同 `AssetId` 且 `in_flight == 0` 的空闲 `cooldown` 会话，零重开原地 **Handoff**（调用 `on_handoff_to_clip()`） |
| 解码器软上限与淘汰 | **软上限 `soft_max_decoders`**：桌面端（`MemoryProfile::desktop`）默认 **`0`（不限制）**，移动端默认 **`12`**（计入 `active + warm_l1 + cooldown`，`warm_l0` 不计入）；`active` 会话受 `ActiveGuard` 保护永不误杀（必发允许超发）。当 `soft_max_decoders > 0` 且超限时依次淘汰「距播放头最远的未锁定 `warm_l1`」→「最老的非置顶空闲 `cooldown`」；普通投机预热满槽时降级保留 `warm_l0` 或跳过，绝不超发 |
| 冷却 TTL 与轨道比例约束 | 默认 `cooldown_ttl = 1500ms`；当 `soft_max_decoders == 0` 时 `max_idle_cooldown_sessions = 0`（不限闲置冷却槽，仅按 TTL 回收）；当 `soft_max_decoders > 0` 时，`RenderNodeEvaluator::set_track_count()` 按有效视频轨道数动态设置 `max_idle_cooldown_sessions = clamp((track_count + 1) / 2, 1, max(1, soft_max_decoders / 3))`，当前帧活跃片段通过 `active_now_clips` 置顶保护不计入闲置槽 |
| 交叠转场必达窗与过站回收 | `overlap_commit_window = 400ms`：交叠转场远于 400ms 仅开 `warm_l0`，进入 400ms 窗口后升为 `warm_l1` 并置 `overlap_committed = true` 不可淘汰；若追帧/跳过导致播放头已越过片段边界，`sync_window()` 会自动回收所有“过站” `warm_l0` / `warm_l1` 会话 |
| 极速 Scrub 保护 | 快速拖动（`keyframe_scrub_mode = true`）时，`sync_window()` 仅执行到期/超限非活跃会话回收后直接返回，**全面抑制投机预热**（既不开 L1 也不开 L0），避免与前台拖拽争抢硬解配额 |
| 前瞻预热窗口与 `prewarm` Strand | 运行期由 `RenderNodeEvaluator::prewarm_window()` 直接扫描 `core::Timeline` 在 `[playhead, playhead ± effective_lookahead(speed)]` 内的视频片段（默认 `prewarm_lookahead = 1000ms`，倍速按 `\|speed\|` 线性放大至 `max_prewarm_lookahead = 4000ms`），每条轨道最多预热最近的 1 个非同源硬切未来片段（`prewarm_dry_run()` 为兼容旧单测的转发入口）。`VideoPipeline::should_dispatch_prewarm()` 提供 `80ms` 步进节流（`include_now_clips = true` 绕过）与 `needs_prewarm_work()` 零目标短路；`prewarm_async()` 切入专属单线程 `EditorRuntime::prewarm` Strand（`prewarm_pool`，线程名 `yacut-prewarm`）并受 `TokenContext(epoch, CancelView)` 取消治理。`YACutPlayer` 配合 `pending_prewarm` 最新值合并与 `InFlightGuard` 异步派发，启动即非阻塞预热首拍，亦提供 `player.prepare(PrepareOptions)` 支持同步等待 |

---

## 4. 算子管线、动态帧元数据与工作色彩空间

为消除同轨异源切换时的分辨率/像素格式冲突，解码与图片加载节点均输出池化包装的 `DynamicDecodedPacket`（[ops.hpp](../src/yacut/editor/ops/ops.hpp)），随帧携带真实的 `raw_frame / TextureKind / hal::PixelFormat / width / height / ColorInfo / HdrStaticMetadata / rotation_cw / flip_horizontal / sar_scale_x / sar_scale_y`。

### 4.1 算子行为一览（`src/yacut/editor/ops/`）

| 算子 | 源码 | 执行器 | 运行时行为 |
| --- | --- | --- | --- |
| `ClipDecodeOp` | [clip_decode_op.cpp](../src/yacut/editor/ops/clip_decode_op.cpp) | `clip_decode_exec(clip_id)` | `acquire_active()` 取热会话并按 `overflow_policy`（`transparent` / `freeze_edge` / `loop`）确定性映射源时刻后解码一帧，填充 `DynamicDecodedPacket` |
| `ImageLoadOp` | [image_load_op.cpp](../src/yacut/editor/ops/image_load_op.cpp) | `clip_io_exec(clip_id)` | 按平台解码器 → `SvgImageDecoder` → `LottieImageDecoder` → `FFmpegSoftImageDecoder` 顺序解码（上限 `4096×4096`），命中/写入 `OpContext` 有界 LRU 缓存（默认 32 条 / 128 MB） |
| `TextRenderOp` | [text_render_op.cpp](../src/yacut/editor/ops/text_render_op.cpp) | `clip_io_exec(clip_id)` | 执行 HarfBuzz/SheenBidi/libunibreak 排版与 4-Pass CPU 光栅化（`DirtyRect` + Box Blur + 字形/整句 LRU 缓存），产出 Straight-Alpha sRGB8+A `DynamicDecodedPacket`（配合 `LayerSizingMode::native_size` 防拉伸，支持 Multi-Outlet 端口 `0..15` 将局部 `span` 独立路由至 `EffectOp`） |
| `ColorNormalizeOp` | [color_normalize_op.cpp](../src/yacut/editor/ops/color_normalize_op.cpp) | `gpu_or_render_exec()` | 见 4.2：GPU 一步完成格式解包、色彩/HDR/3D LUT IDT 与旋转/镜像/SAR；不支持或无 GPU 时回落 CPU SIMD/标量并按需上传 GPU |
| `TransitionOp` | [transition_op.cpp](../src/yacut/editor/ops/transition_op.cpp) | `gpu_or_render_exec()` | `bypass == true` 执行硬切（`progress < 0.5 ? A : B`，单边 EOS 自动回落有效输入）；绑定 `.yafx`（`package_asset_id != 0`）且存在 `custom_shader_renderer()` 时，先对异分辨率 A/B 做画布 `fit_transform` 归一化，经 `LuaEffectParamEvaluator`（Lua 5.4.7 沙箱 / 无脚本直通 `DirectUniformEvaluator`）按每 Shader 独立布局打包 UBO，经 `EffectGpuCache` 绑定各命名 Shader 与纹理并执行 `eval_plan.passes`（Phase 5 Multi-Pass `"rt_*"` 临时 RT 乒乓 + 消费后立即归还池 + `builtin:*` 条件短路）；无包/CPU/失败时平滑降级为 `cross_dissolve` |
| `CompositorOp` | [compositor_op.cpp](../src/yacut/editor/ops/compositor_op.cpp) | `gpu_or_render_exec()` | 按 `layers` 顺序经 `fit_transform_matrix`（等比居中适配画布 + 用户 `LayerTransform`）并透传每层 `desc.blend_mode`（支持 6 种混合模式，默认 `source_over`）完成单次合成输出；支持 `runtime.clear_transparent_canvas` 透明清屏用于透明视频导出 |
| `EffectOp` | [effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp) | `gpu_or_render_exec()` | `bypass == true` 或未绑定包时直通原帧；绑定 `.yafx`（`package_asset_id != 0`）时按输入纹理原始分辨率调用与 `TransitionOp` 共享的 `execute_yafx_package()` 执行单/多 Pass GPU 滤镜链（含 `params.effects[id]` 局部毫秒关键帧热更）；CPU/异常时平滑透传原帧 |
| `MaskApplyOp` | [effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp) | `gpu_or_render_exec()` | **透传占位**（`pass_through`：若 `inputs[0]` 为 `ok` 则原样返回，否则返回 `missing`） |

### 4.2 工作空间精度、`WorkingColorSpace` 与 3D LUT IDT

- **工作空间精度（`WorkingPrecision`）与格式（`OpContext::working_format()`）**：
  - 由 `EditorConfig::working_precision`（`auto_detect` / `bit8` / `float16`）解析到 `EditorRuntime::prefer_float16_working_space`：桌面端默认 `float16`（`RGBA16F` 线性 Premultiplied Alpha），移动端默认 `bit8`（`BGRA8` SDR BT.709 Premultiplied Alpha）；当 `WorkingColorSpace` 为 `bt2020_hdr` 或 `aces_cg` 时，即使在 `auto_detect` 下也会强制请求 `float16`。
  - 运行期当 `renderer.color_convert_renderer() != nullptr && runtime.prefer_float16_working_space` 且 `compositor_renderer()->query_capabilities().supported_output_formats` 包含 `rgba16f` 时，图内工作格式为 `hal::PixelFormat::rgba16f`（`kWorkingColorLinearF16` + `runtime.working_primaries`）；否则回落 `hal::PixelFormat::bgra8`（`kWorkingColor`）。
  - 只要挂载了 GPU 渲染器，`OpContext::output_descriptor()` 在图内恒定输出 `TextureKind::native_texture`（零常驻 staging 浪费），非直通预览 Surface / 软编导出 / Grabber 统一在末端通过 `IGpuContext::readback()` 回读。
- **工程级工作色彩空间（`WorkingColorSpace`）**：
  - `bt709_sdr`（默认）：BT.709 SDR 工作空间，HDR 素材经 BT.2390 映射至 SDR 参考白；
  - `display_p3`：广色域线性 Display P3；
  - `bt2020_hdr`：`RGBA16F` 线性 BT.2020 直通（`working_hdr_passthrough = true`，保留 `>1.0` 线性 HDR 高光不做 BT.2390 压缩）；
  - `aces_cg`：`RGBA16F` ACES AP1 D60 场景线性空间（`working_hdr_passthrough = true`）。
- **GPU 直通与 3D LUT IDT（`ColorNormalizeOp`）**：
  - 当 `color_convert_renderer() != nullptr` 且 `supports_input(*gpu_fmt)` 时，经 `IGpuContext::import_texture()` 导入源帧后直接发起 `hal::ColorConvertRequest`，**在 GPU 侧一次性完成**像素格式解包、色彩转换、**`rotation_cw` / `flip_horizontal` / SAR 输出尺寸**、`hdr_metadata` 与 `preserve_hdr_linear`；
  - 当 `runtime.color_backend != nullptr` 且输出格式为 `rgba16f` 时，调用 `runtime.color_backend->bake_input_lut(pkt->color, req.output_color.primaries)` 生成缓存的 `BakedColorLut3D`（桌面端 OpenColorIO v2 内置 ACES 2.0 / 外部 `.ocio`，ACEScct Log Shaper + 65³ 浮点 3D LUT；移动端轻量 `BuiltinColorBackend`）并传入 `ColorConvertRequest::color_lut` 执行硬件 3D LUT IDT（详见 [color_management.md](color_management.md)）。
- **CPU 归一化回落**：
  - 仅在无 GPU 渲染器、输入格式不被 GPU `color_convert_renderer` 直接支持、或 `cpu_buffer` 导入失败时触发（非 `cpu_buffer` 句柄直接报错，不误当字节流解引用）。
  - 支持 10-bit（`P010` / `YUV*10LE` / `YUVA*10LE`，复用 `core::color_math` BT.2390 + 3×3 色域矩阵）、8-bit `YUV420P`/`NV12`（SIMD `core::simd::yuv420_to_rgb32`）、`YUV422P`/`YUV444P`/`YUVA*`（标量）及 `BGRA8`/`RGBA8`，并执行 CPU 侧 SAR/旋转/水平翻转；若挂载了 GPU 渲染器，还会将结果上传为 GPU `native_texture`（在 `rgba16f` 工作空间下补转一次线性 `rgba16f`）。

---

## 5. 全链路组件构成与执行契约

- **视频管线**（`editor::VideoPipeline`）：`CachedRenderPlanBuilder + render_plan_executor + RenderNodeEvaluator + OpContext + ClipSessionManager + RealClipDecodeSession + ClipDemuxer + ClipDecoder + PreviewSink / ExportSink`；Post-ODT 字幕轨（`SubtitleOverlayRenderer`）不侵入场景 DAG，而是作为可选 `SubtitleOverlayDesc` 注入终端呈现/回读/编码边界（详见 [subtitle_and_font_design.md](subtitle_and_font_design.md) §七）；
- **音频管线**（`editor::AudioPipeline`）：`AudioTrackDecoder + AudioMixer + RealtimeAudioSink / OfflineAudioSink`（独立 `audio_pool` 与按轨 `audio_track_executor`，全部统一经 `core::run_on` 治理，详见 [audio_video_pipeline.md](audio_video_pipeline.md)）；
- **执行状态契约**：统一使用 [exec_result.hpp](../src/yacut/core/runtime/exec_result.hpp) 中的 `ExecStatus`（`ok / missing / no_material / failed / end_of_stream / end_of_file / skipped / cancelled`）与 `ExecError`（`none / invalid_state / execution_failed`）。

---

## 6. 已知未实现项与演进约束（2026-12-19）

1. **占位算子**：`EffectOp` 已在 [effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp) 实装并接入单片段 `clip.effects[]` `.yafx` 滤镜链；仅 `MaskApplyOp` 仍为透传占位，跨轨遮罩 Shader 待接入。
2. **转场高级扩展**：`.yafx` Phase 1–5 全部能力（单/多 Pass GPU 转场与滤镜管线、Lua 5.4.7 参数脚本沙箱 `LuaEffectParamEvaluator`、每 Shader 独立布局 `shaders{}`、Phase 5 声明式 Multi-Pass `"rt_*"` 临时 RT 乒乓与早释放、`builtin:*` 条件短路、`bypass` 与 `overflow` `freeze_edge`/`loop`/`transparent`）均已落地；仅外部第 3/4 视频轨 Matte 输入（`transition_extra_clips`）待按需扩展。
3. **草稿高阶拓扑接入**：`VideoPipeline::build_plan_for_token()` 已完整接入 `SequenceSpec::track_modifiers` 中的 `transitions`（`TransitionBindingSpec`）与 `SequenceSpec::clip_effects`（`ClipEffectSpec`）；调节层（`is_adjustment_layer`）、跨轨遮罩（`matte_source_track`）与 `compound_clips` 仍待后续草稿阶段开放。
