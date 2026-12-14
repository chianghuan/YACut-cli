# YACut.CLI 项目问题总盘点与方案讨论记录

本文记录当前代码库经架构与实现审视后梳理出的问题清单，用于**逐项讨论、确定技术方案并持续更新落地状态**。

---

## 总览表

| 编号 | 优先级 | 模块 | 问题简述 | 当前状态 |
| :--- | :--- | :--- | :--- | :--- |
| `ISSUE-01` | 🔴 P0 | `editor/player` | 停机/刷新超时后强拆图与在途协程裸引用 UAF 风险 | ✅ 已解决 |
| `ISSUE-02` | 🔴 P0 | `pipeline/packet_prefetch` | 取消打断 IO 后消费端可能挂死，且 `read_once` 未先判 `stopped` | ✅ 已解决 |
| `ISSUE-03` | 🔴 P0 | `pipeline/video_decode` | 视频倒放无界帧缓存（移动端 OOM）与分层 B 帧跳包/首包 PTS 风险 | ✅ 已解决 |
| `ISSUE-04` | 🔴 P0 | `editor/player` | `AudioMediaClock` 尚未在播放期正式接管视频主时钟（AV Sync 切入点） | ✅ 已解决 |
| `ISSUE-05` | 🟡 P1 | `pipeline` / `hal` | CPU 像素链路与移动端原生缓冲硬解 / GPU Shader 渲染模型冲突 | ✅ 已落地桌面端 Metal / Vulkan 色转与合成；外部纹理直通部分规划 |
| `ISSUE-06` | 🟡 P1 | `editor/video_pipeline` | 违背 `IGpuContext::executor()` 线程亲和契约（GLES/Metal 隐患） | ✅ 已解决 |
| `ISSUE-07` | 🟡 P1 | `editor/video_pipeline` | 绕过 `BackendRegistry` 硬编码软解，且编译期同步解码首帧写死布局 | ✅ 已解决（`ClipSessionManager` 懒激活） |
| `ISSUE-08` | 🟡 P1 | `platform` / `editor` | `DesktopTexture` / `MetalTextureStorage` / `ExportCpuTexture` 非 standard-layout 指针强转 UB 隐患 | ✅ 已解决 |
| `ISSUE-09` | 🟢 P2 | `editor` / `pipeline` | 10-bit/HDR 色调映射与 NLE 算子产品路径（`effect_op`/`mask_apply` 直通、`transition_op` 写死 dissolve、草稿入口未产出 effects/matte/compound） | ⏸️ 挂起 |
| `ISSUE-10` | 🟢 P2 | `editor/audio_pipeline` | 音频变速不变调（TimeStretch）缺失 | ⏸️ 挂起 |
| `ISSUE-11` | 🔴 P0 | `core/coroutine` | `when_all` / `when_all_on` 最后一个子协程对称转移后永久泄漏协程帧与 `WhenAllState` | ✅ 已解决 |
| `ISSUE-12` | 🔴 P0 | `editor/editor` | `RendererProxy::ContextProxy` 漏转发 `wait_cpu()` 导致 GPU→CPU 同步静默跳过 | ✅ 已解决 |
| `ISSUE-13` | 🔴 P0 | `editor/video_pipeline` | `prewarm` 脱离 `Executor`/`EpochSource` 导致 `prepare` 死锁、换草稿串画与 `<2s` 短片段漏预热 | ✅ 已解决 |
| `ISSUE-14` | 🔴 P0 | `core/runtime` | `SpscAudioRingBuffer::reset()` 与实时音频回调数据竞争及缓存行伪共享 | ✅ 已解决 |
| `ISSUE-15` | 🔴 P0 | `core/coroutine` / `core/runtime` | 运行时并发与内存安全隐患合集（`CoroutineFramePool` 超大帧溢出、`TokenAdmission` 超时溢出、`PlaybackClock` 撕裂读、`TimerExecutor` 取消 UAF、`PreviewSink` 析构 UAF、`FrameBufferPool` 悬垂 `owner`/OOM 异常/漏析构） | ✅ 已解决 |
| `ISSUE-16` | 🔴 P0 | `pipeline` | `ClipDecoder::ExecutionLock` 逃逸 Strand 竞态与 `ClipSessionManager` `warm_l0→active` 并发竞态 | ✅ 已解决 |
| `ISSUE-17` | 🟡 P1 | `hal` / `ffmpeg` / `editor` / `platform` | 模块分层反转与循环依赖（`hal <-> ffmpeg`、`editor <-> platform`、`platform/common -> pipeline`） | ✅ 已解决 |
| `ISSUE-18` | 🟡 P1 | `editor` / `platform` | 渲染线程阻塞、Metal 池析构排空与 `color_normalize_op` 回退校验（架构余项已拆分至 `ISSUE-21`、`ISSUE-22`） | ✅ 已解决 |
| `ISSUE-19` | 🟡 P1 | `core/runtime` | `CachedRenderPlanBuilder` 缓存命中冻结 `EffectOp::local_ts` 且漏算 `transition_extra_clips` | ✅ 已解决 |
| `ISSUE-20` | 🟢 P2 | `build` / `apps` | CMake 默认无头构建缺陷与双端呈现/预览重复（CLI 目标余项已拆分至 `ISSUE-23`） | ✅ 已解决 |
| `ISSUE-21` | 🟡 P1 | `editor` / `platform` / `hal` | 编辑器统一离屏 GPU 渲染所有权、`retarget` 热复用与末端 `readback`（从 `ISSUE-18` 拆分） | ✅ 已解决 |
| `ISSUE-22` | 🟡 P1 | `editor/exporter` / `platform` | `YACutExporter` 通过 `BackendRegistry` 接入 `IVideoEncoder`（硬编优先、软编兜底；从 `ISSUE-18` 拆分） | 待讨论 |
| `ISSUE-23` | 🟢 P2 | `apps/yacut-cli` | 新增面向 AI Agent 的 `yacut-cli` 命令行可执行目标与结构化 JSON 协议（从 `ISSUE-20` 拆分） | ⏸️ 挂起 |
| `ISSUE-24` | 🟡 P1 | `editor` / `platform` / `pipeline` / `core` | 裸指针/裸引用与异步生命周期审计专项（`L-01`~`L-14` 全部收口；`SequenceSpec::compound_clips` 挂起至 `ISSUE-09`，Apple/macOS 改动待实机编测，详见 [lifetime_and_pointer_audit.md](lifetime_and_pointer_audit.md)） | ✅ 已解决（余项已挂起） |

> **近期已解决项（存档备查）**：
> - ✅ 音视频管线统一为 `VideoPipeline`（`RenderPlan + FrameGraphExecutor + ClipSessionManager + ClipDemuxer + ClipDecoder + PreviewSink / ExportSink`）与 `AudioPipeline`（`AudioTrackDecoder + AudioMixer + RealtimeAudioSink / OfflineAudioSink`），全部经 `core::run_on` 治理，执行状态统一为 `ExecStatus` / `ExecError`，封装器为 `ffmpeg::Muxer`。
> - ✅ Token 生产/消费模型反转：已改为「空槽事件驱动 + `PreviewSink` 主时钟保序节律呈现 + 后半段过期早停」。
> - ✅ 音视频与多轨共享单 Reader 争抢：`VideoPipeline`（按 `ClipId` 独立会话）与 `AudioPipeline`（每轨独立解码器）均已隔离独占 Reader。
> - ✅ `AudioPipeline`、视频轨默认伴随音频、草稿音频轨/淡入淡出及 Windows WASAPI / macOS AudioQueue 后端已落地并修复破音问题。
> - ✅ 暂停后 Seek 漏排空与 `driver_id_` 非原子竞态已修复。
> - ✅ 平台分目录（`platform/common`、`platform/windows`、`platform/apple`、`platform/macos`、`platform/ios`、`platform/android`、`apps/windows_preview`、`apps/macos_preview`、`core/executor/platform`）已建立并持续完善。

---

## 问题明细与讨论记录

### `ISSUE-01`（🔴 P0）：`YACutPlayer` 超时强拆 UAF 风险

- **涉及文件**：[player.cpp](../src/yacut/editor/player.cpp)、[player.hpp](../src/yacut/editor/player.hpp)、[player_graph.hpp](../src/yacut/editor/player_graph.hpp)、[video_pipeline.hpp](../src/yacut/editor/video_pipeline.hpp)、[audio_pipeline.hpp](../src/yacut/editor/audio_pipeline.hpp)、[editor.cpp](../src/yacut/editor/editor.cpp)
- **问题描述**：
  1. `shutdown()` 中 `wait_active()` / `wait_audio_idle()` 最多等待 `kDrainTimeout`（2000ms），但**不检查返回值**；如果某个在途解码或 IO 任务超过 2s 未退出，代码会继续执行 `graph_.reset()` 并析构 `Impl`，而在途 `run_token` / `run_audio_block` 仍持有裸引用/裸指针，触发 Use-After-Free。
  2. `refresh_frame()` 派发的 `run_refresh` 协程未纳入 `active_` 计数，一旦 `refresh_frame()` 超时返回后播放器立即析构，会在 0ms 强拆并触发 UAF。
  3. `do_seek()` / `do_rebuild()` 同样丢弃排空等待的返回值，超时后继续 `sync_epoch()` 或 `graph_->compile()`，会与旧协程并发读写 FFmpeg 上下文。
- **方案讨论**：
  1. **统一在途计数（RAII `InFlightGuard`）**：把 `run_token`、`run_refresh`、`run_audio_block` 全部纳入同一个 RAII 在途守卫计数，彻底消灭未计数的“幽灵协程”。
  2. **全链路主动打断**：在停播/析构/Seek 排空前，依次执行停音频设备、停泵、`transport_.stop(admission_)`（递增 epoch + 触发 `CancelView`）、`PreviewSink::abort()`，并新增 `PlayerGraph::abort_in_flight()` → `VideoPipeline::abort_in_flight()`（打断所有片段的 `MediaStreamReader::set_abort(true)` 与 `ClipDemuxer`/预取器）与 `AudioPipeline::abort_in_flight()`（打断音频 `MediaStreamReader::set_abort(true)`），让绝大多数卡在 IO/等待的协程在毫秒级退栈。
  3. **运行期严格判超时**：`do_seek()` / `do_rebuild()` / `do_stop()` / `do_play()` 复卷路径检查排空返回值，超时直接返回 `ErrorCode::timeout`，绝不带病操作底层 Reader 或销毁重建管线。
  4. **所有权保活 + 极端卡死后台托管兜底（Reaper）**：
     - 将图与播放会话核心状态（`PlayerSession`：`graph_`、`media_clock_`、`audio_clock_`、在途计数与信号、以及对 `EditorRuntime` / `VideoSurface` / `IAudioOutput` 的保活引用）封装为 `std::shared_ptr<PlayerSession>`。
     - 所有派发出去的无主协程（`run_token`、`run_refresh`、`run_audio_block`）都按值捕获 `std::shared_ptr<PlayerSession>` 与 `InFlightGuard`，物理上杜绝任何裸引用悬垂。
     - 正常路径 `shutdown()` 在全链路打断后快速同步排空并完成析构；若遇到极端驱动/内核卡死导致排空仍超时，则不强拆、不卡死调用线程，而是将残留的 `std::shared_ptr<PlayerSession>` 移交给外部独立后台收尸线程（独立于 `ThreadPoolExecutor`，避免工作线程自 join 死锁），等在途计数真正归零后再安全执行 `on_pipeline_destroy()`、`graph_->shutdown()` 与释放。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `EditorPlayer.DetachTimeoutReapsSafelyOnBlockedRender`、`EditorPlayer.RefreshFrameTimeoutTrackedAndReapedSafely`、`EditorPlayer.SeekAndRebuildFailWithTimeoutWhenDrainBlocked` 及 `PacketPrefetcher.AbortWakesSuspendedConsumerAndRecoversOnRestart`，全量 478 项单测与真素材套件 100% 通过）

---

### `ISSUE-02`（🔴 P0）：`PacketPrefetcher` 取消挂死与析构裸指针访问风险

- **涉及文件**：[packet_prefetch.hpp](../src/yacut/pipeline/packet_prefetch.hpp)、[packet_prefetch.cpp](../src/yacut/pipeline/packet_prefetch.cpp)、[clip_demuxer.hpp](../src/yacut/pipeline/clip_demuxer.hpp)、[clip_demuxer.cpp](../src/yacut/pipeline/clip_demuxer.cpp)、[clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)
- **问题描述**：
  1. `read_once` 被源侧打断返回 `ErrorCode::cancelled` 时，刻意跳过 `waiter->complete()`，且 `set_epoch()` 不唤醒 `state_->waiter`，`next()` 也不接收 `CancelView`。若消费端此时挂在 `co_await *waiter`，在 `in_flight == 0` 下会永久挂死（真实 `TrackVideoPacketSource` 在 `context.epoch < epoch_` 时返回 `cancelled` 会直接触发）。
  2. `read_once` 入口未先加锁检查 `state->stopped` / `aborted` / `stale` 就直接解引用裸指针 `state->source->next(...)`，析构安全性过度依赖外部手动 `yield_io`，且队列中积压的旧 `generation` 任务会浪费无意义的容器读。
- **方案讨论**：
  1. **`read_once` 入口前置加锁校验**：在调用 `state->source->next(...)` 前检查 `stopped || aborted || seeking || generation != state->generation || context.epoch != state->context.epoch`；命中则直接 `--in_flight` 短路退出（不碰 `source`），若只是代次切换导致过期且存在等待者则唤醒 `waiter` 按新代次重 `arm`。
  2. **彻底修复 `cancelled` 吞 `waiter` 挂死**：
     - 旧事务（`stale`）收到 `cancelled`：依然取出并唤醒 `waiter`，让消费者醒来按新代次重 `arm` 或响应 `stopped`/`aborted`。
     - 当前代次（`!stale`）收到 `cancelled`：置一次性瞬态取消标记 `cancelled_once`（不写入永久 `state->error`）并唤醒 `waiter`，让当前挂起的 `next()` 立即返回 `ErrorCode::cancelled`，后续 `next()`/`seek()`/`restart()` 仍可正常继续。
     - `set_epoch()` 变更代次时同步取出并在锁外唤醒 `waiter`。
  3. **`next()` 支持可选 `CancelView`**：`PacketPrefetcher::next(CancelView = {})` 与 `ClipDemuxer::next(CancelView = {})` 在入口及唤醒循环检查 `cancel.cancelled()`，`ClipDecoder` 透传 `token.context.cancel`。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `SourceCancelledWakesSuspendedConsumerWithoutHanging`、`SetEpochWithSourceReturningCancelledDoesNotHang`、`DestructorSkipsQueuedReadOnceWithoutTouchingSource`、`NextRespectsCancelViewImmediately` 4 项回归测试，全量 482 项单测与真素材套件 100% 通过）

---

### `ISSUE-03`（🔴 P0）：视频倒放无界内存（OOM）与分层 B 帧跳包风险

- **涉及文件**：[frame_reorder.hpp](../src/yacut/pipeline/frame_reorder.hpp)、[frame_reorder.cpp](../src/yacut/pipeline/frame_reorder.cpp)、[clip_decoder.hpp](../src/yacut/pipeline/clip_decoder.hpp)、[clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)、[video_decoder.hpp](../src/yacut/hal/video_decoder.hpp)、[soft_video_decoder.hpp](../src/yacut/ffmpeg/soft_video_decoder.hpp)、[soft_video_decoder.cpp](../src/yacut/ffmpeg/soft_video_decoder.cpp)
- **问题描述**：
  1. `FrameReorderBuffer` 没有任何帧数或字节数上限。长 GOP 视频（如 4K 30fps、GOP=250~300）倒放时，会把整段未压缩帧全部缓存在内存（数 GB），在 iOS/Android 必然 OOM。
  2. `clip_decoder.cpp` 倒放优化跳过 `packet.pts > source_ts` 的包，在分层 B 帧（Hierarchical B-frames）下会破坏参考链导致花屏或解码失败；同时跳包还会跳过 `++probes`，在等待迟到 B 帧时反而造成空转与误判 `missing`。
  3. 直接把段内未解码首包 PTS 记为 `segment_start_pts_` 在 Open-GOP（CRA + RADL/RASL）或含容器 Edit List 的码流上可能偏大，导致误判缺失或提前触发回退。
  4. 容器到达 `container_eof` 时未向解码器发 EOF 排空信号（`avcodec_send_packet(nullptr)`），导致含 B 帧或帧级多线程解码的片尾最后几帧滞留在解码器 DPB 中丢失。
- **方案讨论**：
  1. **有界倒放滑窗 + 超长 GOP 分段回退**：
     - 为 `FrameReorderBuffer` 增加硬预算 `Budget{max_frames = 60, max_bytes = 128 MiB}`（经 `ClipDecoderConfig::reorder_budget` 可配置），准确追踪 `cached_bytes_`；超限时淘汰缓冲头部最旧帧（至少保留 2 帧以维持安全点与候选帧），并记录 `evicted_max_pts_`。
     - 倒放期间若目标帧未命中且本段曾发生头部淘汰（且已解码推进到/越过目标或流耗尽），自动触发子窗口回退（`flush` + `reorder_.clear()` + `demux_.seek(source_ts)`），把超长 GOP 切成受预算约束的若干子窗口倒放；正常短 GOP 零额外开销。
  2. **移除有害的倒放跳包逻辑**：删除 `clip_decoder.cpp` 中 `packet.pts > source_ts` 的 `continue` 跳包分支，保证分层 B 帧参考链完整且探测计数正常推进。
  3. **以实际解码产出的最小帧 PTS 定义 `segment_start_pts_`**：改在 `decoder_->retrieve()` 成功产出帧时以 `min(decoded_pts)` 维护 `segment_start_pts_`，天然同时兼容 Closed-GOP、Open-GOP（RADL/RASL）与 Edit List。
  4. **补齐解码器 EOF 排空（`IVideoDecoder::signal_end_of_stream()`）**：`FFmpegSoftVideoDecoder` 在待发包清空后发送 `avcodec_send_packet(nullptr)` 并由 `flush()` 复位排空态；`ClipDecoder` 在收到 `container_eof` 时排空所有尾帧进 `reorder_` 再 `mark_end()`。
  5. **正放长 GOP Seek 实时早丢废帧（`FrameReorderBuffer::prune_forward()`）**：正放追帧期间仅保留 `pts <= source_ts` 中最大的 1 帧及 `> source_ts` 的帧，使正放跨长 GOP 寻帧时的解码帧池峰值恒定在 `1~2` 帧。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 7 项回归测试覆盖帧/字节预算子窗口回退、分层 B 帧参考链、Open-GOP RADL、解码器 EOF 排空与正放早丢，全量 493 项单测与真素材套件 100% 通过）

---

### `ISSUE-04`（🔴 P0）：`AudioMediaClock` 尚未在播放期正式接管视频主时钟

- **涉及文件**：[playback_clock.hpp](../src/yacut/core/runtime/playback_clock.hpp)、[playback_clock.cpp](../src/yacut/core/runtime/playback_clock.cpp)、[audio_media_clock.hpp](../src/yacut/core/runtime/audio_media_clock.hpp)、[audio_media_clock.cpp](../src/yacut/core/runtime/audio_media_clock.cpp)、[player.cpp](../src/yacut/editor/player.cpp)
- **问题描述**：
  - `AudioMediaClock` 虽然已接入硬件回调统计消费帧数与 `device_latency`，但 `YACutPlayer` 仍将 `WallMediaClock` 注入视频流水线，导致高延迟蓝牙耳机（150~300ms）与长时播放声卡晶振漂移无法对齐。
  - 同时直接替换 `AudioMediaClock` 存在 4 个隐患：`MockAudioOutput` / 无音频场景冻屏、声卡中途断流卡死、`Transport` 墙钟与视频音频时钟分裂导致片尾提前截断或误 `skip_to`、以及流尾 `ring` 读空后 `consumed == 0` 却持续刷新 `last_callback_wall_ns_` 导致 `playhead` 卡在 `duration - device_latency`。
- **方案讨论**：
  1. **新增统一自适应主时钟 `PlaybackClock : public IMediaClock`**：组合 `WallMediaClock` + `AudioMediaClock`，实现三态无锁自动切换：
     - **Wall 模式（默认）**：无音频设备/无音轨/或 `MockAudioOutput` 未产生真实硬件回调时走墙钟；
     - **Audio Master 模式（自动接管）**：硬件回调真实消费样本（`consumed > 0` 且距上次回调 ≤ `stall_threshold` 默认 150ms）时无缝以声卡时钟为准，自动扣除 `device_latency` 与对齐晶振；静音期间因混音照常产出全 0 PCM 帧，仍保持硬件晶振锁定；
     - **断流平滑降级**：若播放中硬件回调停滞超过 `stall_threshold`，以当前已达 `playhead` 无缝重锚到墙钟继续推进（单调不倒退），恢复后可重新接管；
     - **启动缓冲防微跳**：刚 `start` 音频设备但首拍回调尚未到达的短暂窗口（默认 ≤ 80ms）内保持在锚点不提前跑偏，超时仍无回调（如 `MockAudioOutput`）自动回落墙钟。
  2. **修复片尾 `device_latency` 排空**：音频预渲染到达 `total_samples` 后置 `audio_eos_ = true`，硬件回调在流尾补静音排空硬件缓冲时按 `requested_frames` 继续推进 `AudioMediaClock`，确保高延迟设备最后 `device_latency` 的音画完整播完并精确抵达 `duration`。
  3. **统一 `YACutPlayer` 时钟视图**：视频 `PreviewSink`、过期早停、`tick()` 的追帧 `skip_to` 与自然结束判定、`pause()` 落点冻结及 `snapshot()` 播放态播头全部统一对齐到 `PlaybackClock`。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `PlaybackClock` 自适应主时钟、`Transport::pause_at()` 与音频流尾 `device_latency` 排空；新增 `PlaybackClock` 3 项时钟状态机测试与 `AudioPipeline.PlayerAudioMasterDrainsBluetoothLatencyAtEosAndKeepsClockWhileMuted` 端到端测试）

---

### `ISSUE-05`（🟡 P1）：CPU 像素链路与移动端原生缓冲硬解 / GPU 渲染冲突

- **涉及文件**：[video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)、[render_graph_evaluator.cpp](../src/yacut/editor/render_graph_evaluator.cpp)
- **问题描述**：
  - CPU 兜底链路需先转 RGBA8 再上传（带宽膨胀 2.67×），与移动端原生缓冲硬解 / GPU Shader 渲染模型冲突。
- **决议与状态**：`✅ 已落地桌面端 Metal / Vulkan 色转与合成路径`（已迁移至 `RenderPlan` 的 `ColorNormalizeOp → CompositorOp`；Apple 侧提供 `CVPixelBuffer → CVMetalTextureCache` 导入路径，Vulkan 侧当前为 CPU 平面上传后 GPU 色转/合成；CPU SIMD 兜底保留。Android / iOS 等外部纹理直通与硬件编码后续补齐）

---

### `ISSUE-06`（🟡 P1）：违背 `IGpuContext::executor()` 线程亲和契约

- **涉及文件**：[render_graph_evaluator.cpp](../src/yacut/editor/render_graph_evaluator.cpp)、[renderer.hpp](../src/yacut/hal/renderer.hpp)
- **问题描述**：
  - `hal/renderer.hpp` 明确规定 GPU 上传与合成必须绑定到 `IGpuContext::executor()`。
- **决议与状态**：`✅ 已解决`（`RenderGraphEvaluator` 与 `MetalGpuContext` / `VulkanGpuContext` 均绑定专属单线程 GPU 执行器）

---

### `ISSUE-07`（🟡 P1）：硬编码软解与编译期同步探测首帧布局

- **涉及文件**：[video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)、[render_graph_evaluator.cpp](../src/yacut/editor/render_graph_evaluator.cpp)、[backend_registry.hpp](../src/yacut/core/backend/backend_registry.hpp)
- **问题描述**：
  - 建管线期硬编码 `FFmpegSoftVideoDecoder` 会绕过 `BackendRegistry`，且在 compile 期同步解首帧写死像素布局，既拖慢冷启动又阻断同轨异分辨率切源。
- **决议与状态**：`✅ 已解决`（`ClipSessionManager` 按 `ClipId` 懒激活并通过 `BackendRegistry` 优先选择硬件解码器、不支持时自动回落 FFmpeg 软解）

---

### `ISSUE-08`（🟡 P1）：非 standard-layout 纹理封装结构体指针强转 UB 隐患

- **涉及文件**：[cpu_renderer.cpp](../src/yacut/platform/common/cpu_renderer.cpp)、[metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm)、[exporter.cpp](../src/yacut/editor/exporter.cpp)
- **问题描述**：
  - `DesktopTexture`、`MetalTextureStorage`（含 ARC `id<MTLTexture>`、`std::vector`、`FrameRef`、自定义析构）以及 `ExportCpuTexture` 均属于非 standard-layout 类型，但上层通过 `handle.as<hal::GpuTexture>()` 直接把外层对象指针强转为 `hal::GpuTexture*` 访问，在 C++ 标准下属于未定义行为（UB）。
- **方案讨论**：将全部 7 处后端纹理存储结构体（`MetalTextureStorage`、`VulkanTextureStorage`、`DesktopTexture`、`CpuTextureStorage`、`ExportCpuTexture`、`GrabCpuTexture`、`MockTexture`）改为公有继承 `hal::GpuTexture`（保持无虚函数），在 `hal/renderer.hpp` 提供 `to_texture_payload` / `texture_storage_cast`，池中统一存基类子对象指针（`Derived* → GpuTexture* → void*`），使 `FrameRef::as<hal::GpuTexture>()` 严格同型往返无 UB、后端向下转型合法且完整保留 RAII。
- **决议与状态**：`✅ 已解决`（2026-12-14 已全部落地并通过全量构建与单测）

---

### `ISSUE-09`（🟢 P2）：10-bit/HDR 色调映射与 NLE 算子产品路径

- **涉及文件**：[video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)、[render_graph_evaluator.cpp](../src/yacut/editor/render_graph_evaluator.cpp)、[effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp)、[transition_op.cpp](../src/yacut/editor/ops/transition_op.cpp)、[draft_loader.cpp](../src/yacut/draft/draft_loader.cpp)
- **问题描述**：
  1. ~~视频单轨多素材切源与同轨交叠转场~~：已随 `RenderPlan + ClipSessionManager` 落地。
  2. ~~Scrub 拖动预览接入 `YACutPlayer`~~：已落地 `begin_scrub` / `scrub_to` / `end_scrub`、`ScrubPlanner` 异步合并与双层取消。
  3. **10-bit/HDR 色调映射**：需补齐 HLG / PQ 到 SDR 的完整色调映射与 10-bit 工作空间。
  4. **Effect / Matte / Compound 未接入产品路径**：`SequenceSpec::clip_effects` / `track_modifiers` / `compound_clips` 目前无草稿入口生产者，`EffectOp` / `MaskApplyOp` 为透传，`TransitionOp` 仅实现 dissolve；另启用复合片段跨帧缓存时需同步将 `CompoundClipSpec` 内的裸 `const Timeline*` / `const EffectParams*` 升级为 `std::shared_ptr<const ...>`（原 `ISSUE-24 / L-14` 挂起余项）。
- **方案讨论**：_待讨论_
- **决议与状态**：`⏸️ 挂起`

---

### `ISSUE-10`（🟢 P2）：音频变速不变调（TimeStretch）缺失

- **涉及文件**：[audio_pipeline.cpp](../src/yacut/editor/audio_pipeline.cpp)
- **问题描述**：
  - 当前音频变速采用线性重采样（变速会变调），尚未接入 WSOLA 等变速不变调算法（以及“是否保持音调”的片段开关）。（原闸门 / 源运行时两层包装已清理完毕。）
- **方案讨论**：_待讨论_
- **决议与状态**：`⏸️ 挂起`

---

### `ISSUE-11`（🔴 P0）：`when_all` / `when_all_on` 协程帧与 `WhenAllState` 永久泄漏

- **涉及文件**：[when_all.hpp](../src/yacut/core/coroutine/when_all.hpp)、[detached.hpp](../src/yacut/core/coroutine/detached.hpp)
- **问题描述**：
  - `run_child` 为 `SpawnedCoroutine`，末尾执行 `co_await ResumeHandle{state->complete(index, std::move(value))}`。
  - 当最后一个子任务在父协程所在执行器（或无 `continuation_executor`）完成时，`state->complete()` 返回非空 `parent` 句柄；`ResumeHandle::await_suspend` 直接对称转移回 `parent` 并丢弃 `run_child` 自身句柄。
  - 结果 `run_child` 永不恢复、永不到达 `final_suspend()`，其协程帧与持有的 `std::shared_ptr<WhenAllState<T>>`（含 `results_`）永久泄漏。每次多输入节点求值（`frame_graph_executor.cpp:166`）和多轨混音（`audio_mixer.cpp:93`）均会触发。
- **方案讨论**：
  - 方案 A（最小改动）：在 `ResumeHandle::await_suspend(std::coroutine_handle<> self)` 中先将 `handle` 拷贝到栈局部变量 `next`，再调用 `self.destroy()` 销毁 `run_child` 帧，最后返回 `next` 完成对称转移。
  - 方案 B（推荐，更符合 C++20 协程生命周期规范）：为 `run_child` 引入专用 `WhenAllChildCoroutine`，通过 `co_return state->complete(...)` 将待恢复句柄存入 `promise`，在 `final_suspend` 的 `await_suspend(self)` 中拷贝 `next`、`self.destroy()` 并对称转移返回 `next`，确保所有局部变量自然析构后再销毁帧。
- **决议与状态**：`✅ 已解决`（2026-12-14 已按方案 B 落地 `WhenAllChildCoroutine`，新增 `WhenAllAsyncSymmetricTransferDoesNotLeakFramesOrState` 与 `WhenAllOnCrossExecutorDoesNotLeakFrames` 回归测试验证无帧与状态泄漏）

---

### `ISSUE-12`（🔴 P0）：`RendererProxy::ContextProxy` 漏转发 `wait_cpu()`

- **涉及文件**：[editor.cpp](../src/yacut/editor/editor.cpp)、[renderer.hpp](../src/yacut/hal/renderer.hpp)
- **问题描述**：
  - `YACutEditor::RendererProxy::ContextProxy`（`editor.cpp:59-75`）覆写了 `executor()`、`texture_pool()`、`import_texture()`，但遗漏了 `wait_cpu(core::FrameSync)`，直接继承了 `IGpuContext::wait_cpu()` 恒返回 `true` 的空实现。任何经由 `RendererProxy::context()` 触发的 GPU→CPU 同步都会静默跳过等待。
- **决议与状态**：`✅ 已解决`（2026-12-14 已在 `editor.cpp` 补齐 `ContextProxy::wait_cpu()` 转发）

---

### `ISSUE-13`（🔴 P0）：`prewarm` 脱离 `Executor`/`EpochSource` 导致 `prepare` 死锁、换草稿串画与短片段漏预热

- **涉及文件**：[editor_runtime.hpp](../src/yacut/editor/editor_runtime.hpp)、[clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp)、[render_graph_evaluator.cpp](../src/yacut/editor/render_graph_evaluator.cpp)、[video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)、[player.cpp](../src/yacut/editor/player.cpp)
- **问题描述**：
  - 原 `VideoPipeline` 自建后台预热线程与 `prewarm_done_cv_`/`seq` 状态机，导致 `prepare(wait_ready=true)` 被 `prewarm_ahead()` 覆盖死锁、`abort_in_flight` 漏唤醒、换草稿期间并发 prewarm 串画，且单点 `playhead ± 2s` 采样漏掉 `<2s` 短片段。
- **决议与状态**：`✅ 已解决`（2026-12-14 已重写预热架构：移除自建预热线程与手写 cv/seq，统一纳入 `EditorRuntime::prewarm` Strand、`TokenContext(epoch, CancelView)` 与 `PlayerSession::InFlightGuard`；`RenderGraphEvaluator::prewarm_window` 改为每轨最多预热 1 个未来片段的区间扫描、默认 `1000ms` 窗口按倍速缩放至 `4000ms` 与稳态零开销短路；`ClipSessionManager` 补齐 `CancelView` 丢弃、`retain_matching_sessions`、`acquire_active` 源校验、`warm_l0→active` 并发守卫、`evict_one_locked` 不远踢近保护与过站僵尸 `warm_l0/l1` 回收；新增 6 项回归测试）

---

### `ISSUE-14`（🔴 P0）：`SpscAudioRingBuffer::reset()` 实时线程数据竞争与伪共享

- **涉及文件**：[spsc_audio_ring.hpp](../src/yacut/core/runtime/spsc_audio_ring.hpp)、[spsc_audio_ring.cpp](../src/yacut/core/runtime/spsc_audio_ring.cpp)
- **问题描述**：
  - `reset()` 未等待已在执行中的实时音频回调 `read_or_silence()` 退出即清零 `write_pos_`/`read_pos_`/`played_frames_`，可能将旧高位 `read_pos_` 写回导致持续静音；且 `read_pos_` 与 `write_pos_` 同缓存行存在伪共享。
- **决议与状态**：`✅ 已解决`（2026-12-14 已引入 `active_readers_`/`active_writers_` + `seq_cst` 无锁 Dekker 守卫让 `reset()` 等待在途拷贝退出，实时回调全程无锁；按 128B 缓存行隔离控制面/生产/消费字段；新增 `SpscRingConcurrentResetNeverCorruptsReadOrWritePosition` 并发压测回归）

---

### `ISSUE-15`（🔴 P0）：核心运行时并发与内存安全隐患合集

- **涉及文件**：[frame_allocator.cpp](../src/yacut/core/coroutine/frame_allocator.cpp)、[token_admission.hpp](../src/yacut/core/runtime/token_admission.hpp)、[audio_media_clock.cpp](../src/yacut/core/runtime/audio_media_clock.cpp)、[playback_clock.cpp](../src/yacut/core/runtime/playback_clock.cpp)、[timer_executor.cpp](../src/yacut/core/executor/timer_executor.cpp)、[preview_sink.cpp](../src/yacut/core/runtime/preview_sink.cpp)、[buffer_pool.cpp](../src/yacut/core/runtime/buffer_pool.cpp)
- **问题描述**：
  1. `CoroutineFramePool::allocate`：`round_up_block(needed)` 将大于 4096 字节的请求截断回 4096，一旦在生产启用即触发堆溢出；且未提供 `std::align_val_t` 重载。
  2. `TokenAdmission::acquire`：默认超时 `milliseconds::max()` 传入 `cv.wait_for` 触发 `steady_clock::now() + max` 有符号整数溢出 UB。
  3. `AudioMediaClock` / `PlaybackClock`：`reset()` 顺序更新多个独立原子无版本号/seqlock，并发 `snapshot()` 可能读到“新锚点 + 旧 `consumed_frames_`”并被 `clamp_monotonic()` 永久锁死。
  4. `TimerExecutor`：`Handle::cancel()` 未持锁修改 `cancelled` 存在恢复已销毁协程帧的 UAF 窗口；析构时不排空 `heap_` 导致挂起协程永久泄漏。
  5. `PreviewSink`：生产代码残留 `// DBG-FLYWIRE：定位完删除` 全局锁 `std::map`（L38-82）；回调解锁后通过裸指针 `owner->drive_paced()`（L115-119）存在与析构并发的 UAF 隐患。
  6. `FrameBufferPool`：`BufferSlot::owner` 为非拥有裸指针；`allocate_uninitialized` 抛 `std::bad_alloc` 跨越 `Task` 边界直接 `std::terminate()`；`std::free` 释放 placement-new 的 `BufferSlot` 未调用析构函数。
- **决议与状态**：`✅ 已解决`（2026-12-14 已将 `AudioMediaClock`/`PlaybackClock` 20 个独立原子收敛为 `std::mutex` + 实时回调 `try_lock` + 无损 `pending_frames_`；`TimerExecutor` 取消改持共享 `mutex_` 并在析构排空挂起句柄；`PreviewSink` 补齐 `active_callbacks`/`drive_done_cv` 析构排空并将 `dbg_record_source_pts` 纳入 `YACUT_TRACE_PTS` 门控；修复 `CoroutineFramePool::round_up_block` >4096B 截断与 `TokenAdmission::acquire` `milliseconds::max()` 溢出；`FrameBufferPool` 内部状态抽为 `shared_ptr<PoolState>`（仅借出态槽位保活、空闲槽位零循环引用、`~FrameBufferPool()` 置 `closed` 并锁外清理空闲槽位），全面改为 `std::malloc` / `new (std::nothrow)` + `delete` 消除 `bad_alloc` 与漏析构，新增 3 项回归测试）

---

### `ISSUE-16`（🔴 P0）：`ClipDecoder` Strand 逃逸与 `ClipSessionManager` 并发升级竞态

- **涉及文件**：[clip_decoder.hpp](../src/yacut/pipeline/clip_decoder.hpp)、[clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)、[clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp)
- **问题描述**：
  1. `ClipDecoder` 的 `ExecutionLock` 为无锁设计，但 4 处 `co_await decoder_->retrieve(token)` 未包 `core::await_on(executor_, ...)`，异步硬解回调可能逃逸 Strand 竞态访问 `ExecutionLock`。
  2. `ClipSessionManager` `warm_l0 → active` 升级未纳入 `opening_clips` 守卫。
- **决议与状态**：`✅ 已解决`（2026-12-14 已给 `ClipDecoder::ExecutionLock` 补 `std::mutex` 保护并将 4 处 `decoder_->retrieve(token)` 统一包上 `core::await_on(executor_, ...)`；`ClipSessionManager` 已补 `opening_clips` 守卫）

---

### `ISSUE-17`（🟡 P1）：模块分层反转与循环依赖

- **涉及文件**：[hal/encoded_packet.hpp](../src/yacut/hal/encoded_packet.hpp)、[ffmpeg/CMakeLists.txt](../src/yacut/ffmpeg/CMakeLists.txt)、[pipeline/clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)、[editor/CMakeLists.txt](../src/yacut/editor/CMakeLists.txt)、[platform/macos/CMakeLists.txt](../src/yacut/platform/macos/CMakeLists.txt)、[platform/windows/CMakeLists.txt](../src/yacut/platform/windows/CMakeLists.txt)、[platform/common/CMakeLists.txt](../src/yacut/platform/common/CMakeLists.txt)
- **问题描述**：
  1. `hal <-> ffmpeg` 循环：`hal/encoded_packet.hpp` 与 `hal/media_info.hpp` 反向包含 `yacut/ffmpeg/encoded_packet.hpp`，`pipeline/clip_decoder.cpp` 直接调用 `ffmpeg::is_non_reference_slice()`（无 FFmpeg 时无法链接）；同时 `yacut_ffmpeg` 引用了 9 个 `hal` 头却未在 CMake 中链接 `yacut::hal`。
  2. `editor <-> platform` 循环：`editor` 依赖 `yacut::platform_common`（且在 `src/yacut/CMakeLists.txt` 中位于 `platform` 之前），而 `platform/macos` 与 `platform/windows` 因 `VideoSurface` / `present_geometry` 位于 `editor/` 反向 `PUBLIC` 依赖 `yacut::editor`。
  3. `platform/common -> pipeline` 倒挂：`cpu_renderer.cpp` 反向依赖 `pipeline/simd/pixel_kernels.hpp`。
- **方案讨论**：
  1. `present_geometry.{hpp,cpp}` 与 `simd/pixel_kernels`（纯平台无关几何与像素算术）下沉至 `core/`；
  2. `EncodedPacket` DTO 与 `VideoSurface` 归位 `hal/`（保持 `yacut_hal` 100% 纯头文件 INTERFACE 库），不留历史转发头；`is_non_reference_slice()` 迁入 `pipeline/clip_decoder.cpp`；`ffmpeg/CMakeLists.txt` 显式链接 `PUBLIC yacut::hal`；
  3. `platform/macos`、`platform/windows` 移除 `yacut::editor` 依赖，`platform/common` 移除 `yacut::pipeline` 依赖，`src/yacut/CMakeLists.txt` 中 `platform` 排在 `editor` 之前，整棵依赖树恢复严格单向 DAG。
- **决议与状态**：`✅ 已解决`（2026-12-14 已全部落地并通过全量构建与单测）

---

### `ISSUE-18`（🟡 P1）：渲染线程阻塞、Metal 池析构排空与 `color_normalize_op` 回退校验

- **涉及文件**：[image_load_op.cpp](../src/yacut/editor/ops/image_load_op.cpp)、[color_normalize_op.cpp](../src/yacut/editor/ops/color_normalize_op.cpp)、[videotoolbox_decoder.cpp](../src/yacut/platform/apple/videotoolbox_decoder.cpp)、[metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm)、[cocoa_surface.cpp](../src/yacut/platform/macos/cocoa_surface.cpp)、[cocoa_window.mm](../src/yacut/platform/macos/cocoa_window.mm)、[win32_surface.cpp](../src/yacut/platform/windows/win32_surface.cpp)、[vulkan_swapchain.cpp](../src/yacut/platform/vulkan/vulkan_swapchain.cpp)、[vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp)
- **问题描述**：
  1. `image_load_op` 在 GPU 渲染 Strand 上做同步磁盘 IO + 解码，且无界 `image_cache` 内存膨胀。
  2. `VideoToolboxVideoDecoder::retrieve()` 在协程内用 `cv_.wait_for(5ms)` 轮询阻塞工作线程；`MetalGpuContext::clear_pools()` / `~Impl()` 未排空在途 `MTLCommandBuffer` 即释放池与 `CVMetalTextureCache`。
  3. `cocoa_surface` / `win32_surface` 上屏前在呈现线程同步 `wait_cpu()`（Vulkan 为 `UINT64_MAX` 无限等待）；`color_normalize_op` GPU 导入失败未按契约回退 CPU 且 CPU 路径未校验 `TextureKind::cpu_buffer`。
- **决议与状态**：`✅ 已解决`（2026-12-14 全部落地并通过 508 项单测与预览构建：`ImageLoadOp` 路由至 `clip_io_exec()` + 条目/字节双上限 LRU；`VideoToolboxVideoDecoder::retrieve()` 改为 `CallbackAwaiter` 协程挂起；Windows Vulkan 上屏改为 `VkTimelineSemaphoreSubmitInfo` GPU-to-GPU 同步，macOS Metal 上屏利用同 `MTLCommandQueue` GPU 保序并经 `[cmd addCompletedHandler:...]` 保活 `FrameRef`，同时保留 `wait_cpu()` 给非直通/CPU 回读路径使用且 Vulkan `wait_timeline` 收敛为 2s 超时；`MetalGpuContext::clear_pools()` / `~Impl()` 释放池前排空 timeline；`color_normalize_op` 补齐 `cpu_buffer` 回退与校验。原第 2 条架构重构项已独立拆分至 `ISSUE-21` 与 `ISSUE-22`）

---

### `ISSUE-19`（🟡 P1）：`CachedRenderPlanBuilder` 缓存失效漏洞

- **涉及文件**：[render_plan.cpp](../src/yacut/core/runtime/render_plan.cpp)、[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp)
- **问题描述**：
  - 缓存命中分支（L442-476）未更新 `EffectOp::local_ts`（动画特效在整个有效区间内时间戳冻结）；`compute_valid_interval()`（L44-73）漏算了 `track_modifiers[t].transition_extra_clips`（且 `decode_bindings_` 也未绑定额外转场素材），且 `can_reuse` 未校验 `canvas_width` / `canvas_height` 变化。
- **方案讨论**：
  - `compute_valid_interval()` 纳入所有 `track_modifiers[t].transition_extra_clips` 的起止边界；`CachedRenderPlanBuilder` 补齐 `cached_canvas_width_`/`cached_canvas_height_` 复用校验、新增 `effect_bindings_` 在缓存命中时分别按 `warp(clip, pts)`（片段特效）与 `pts`（调节层特效）原地刷新 `EffectOp::local_ts`，并将 `decode_bindings_` 查找范围扩展至 `transition_extra_clips`。
- **决议与状态**：`✅ 已解决`（2026-12-14 已落地并新增 `CachedBuilderUpdatesClipAndAdjustmentEffectLocalTs` 与 `CachedBuilderRespectsTransitionExtraClipIntervalAndCanvasChange` 回归测试）

---

### `ISSUE-20`（🟢 P2）：CMake 默认无头构建缺陷与双端呈现/预览重复

- **涉及文件**：[CMakeLists.txt](../CMakeLists.txt)、[src/yacut/platform/CMakeLists.txt](../src/yacut/platform/CMakeLists.txt)、[src/yacut/platform/windows/CMakeLists.txt](../src/yacut/platform/windows/CMakeLists.txt)、[src/yacut/platform/common/present_blit.cpp](../src/yacut/platform/common/present_blit.cpp)、[apps/preview_common/preview_host.hpp](../apps/preview_common/preview_host.hpp)、[apps/macos_preview/main.cpp](../apps/macos_preview/main.cpp)、[apps/windows_preview/main.cpp](../apps/windows_preview/main.cpp)
- **问题描述**：
  1. 根 `CMakeLists.txt` 仅在开启桌面预览时启用 `OBJCXX`，导致 macOS/iOS 无头构建失败；`platform/windows` 整库（含无头 WIC）被绑死在桌面预览开关下。
  2. `macos_preview` 与 `windows_preview` 重复 ~450 行播控/指标/Scrub 代码，且 macOS 缺少 `E` 键后台导出；`cocoa_surface` / `win32_surface` 重复 ~80 行 CPU letterbox 逻辑且均忽略 `FillMode`。
- **决议与状态**：`✅ 已解决`（2026-12-14 已落地并通过 508 项无头单测与预览构建：`APPLE` 下无条件启用 `OBJCXX`；`WIN32` 默认编入无头后端并将 `wic_image_decoder_test`/`win32_display_color_test` 纳入默认单测；`platform/common/present_blit` 统一双端 CPU 缩放与 `FillMode`；`apps/preview_common/preview_host.hpp` 抽离双端预览公共逻辑并为 macOS 补齐 `E` 键后台导出与 `--cpu` 选项。原 CLI 目标项已独立拆分至 `ISSUE-23`）

---

### `ISSUE-21`（🟡 P1）：编辑器统一离屏 GPU 渲染所有权、`retarget` 热复用与末端 `readback`

- **来源**：从 `ISSUE-18` 拆分的架构专项。
- **涉及文件**：[editor.cpp](../src/yacut/editor/editor.cpp)、[editor.hpp](../src/yacut/editor/editor.hpp)、[renderer.hpp](../src/yacut/hal/renderer.hpp)、[surface.hpp](../src/yacut/hal/surface.hpp)、[win32_surface.cpp](../src/yacut/platform/windows/win32_surface.cpp)、[cocoa_surface.cpp](../src/yacut/platform/macos/cocoa_surface.cpp)、[exporter.cpp](../src/yacut/editor/exporter.cpp)、[grabber.cpp](../src/yacut/editor/grabber.cpp)
- **问题描述**：
  - 当前 `VulkanRenderer` / `MetalRenderer` 的所有权倒挂在 `VideoSurface`（预览窗口）上，`YACutEditor` 自身仅持有 `DesktopCpuRenderer`。一旦 `detach_target()` 摘掉窗口切去 `exporter` / `grabber`，GPU 上下文消失，不得不强拆 `shared_graph_` 丢失所有已预热的解码会话；同时离线导出与抽帧只能走 CPU 渲染，无法享受 GPU 加速，且未来与 GPU 预览的滤镜/转场存在画面一致性风险。
- **已初步对齐的方向**：
  1. **渲染管线所有权归位 `YACutEditor`**：编辑器启动时通过能力探测创建离屏 `IRenderer`（有可用 GPU 优先 Metal/Vulkan，无显卡或驱动不可用自动静默回退 `DesktopCpuRenderer`），使 `Decode → ColorNormalize → Effect → Mask → Transition → Compositor` 全段脱离窗口存在。
  2. **末端直通 / 回读分离**：
     - 支持直通的预览 `VideoSurface`（Win32+Vulkan、Cocoa+Metal）绑定/共享编辑器同一个 `IGpuContext` 走 GPU-to-GPU 上屏；
     - 不支持直通的 `Surface`、软编 `Exporter` 与截帧 `Grabber` 在 Compositor 之后的末端走统一 `IGpuContext::readback`（复用 `wait_cpu`）。
  3. **`detach_target()` / `retarget` 100% 热复用**：`player ↔ grabber ↔ exporter` 切换时保留 `shared_graph_`，不再因 GPU 图销毁重建。
- **方案讨论**：
  1. **单向依赖与能力注册（`BackendKind::renderer`）**：在 `hal::renderer.hpp` 新增 `RendererBackend`、`ReadbackTarget`、跨线程 `IGpuContext::readback()`（保留 `wait_cpu()`）与 `IRenderer::reset_pools()`；Windows/Apple 平台后端注册 `"vulkan"` / `"apple_metal"` 渲染工厂（Windows 无头模式默认解锁 `platform_vulkan`，Vulkan SwapChain 扩展改为乐观探测，无显示器/无显卡静默回退）；`YACutEditor` 按 `EditorConfig::{prefer_gpu, preferred_renderer}` 经 `BackendRegistry` 懒创建离屏 `std::shared_ptr<hal::IRenderer>`，失败或 `prefer_gpu=false` 时回落 `DesktopCpuRenderer`；`clone()` 独立懒建渲染器不共享执行器与纹理池。
  2. **所有权翻转与强保活防逆序析构**：删除 `YACutEditor::RendererProxy` 与 `VideoSurface::{renderer(), on_pipeline_destroy()}`，改为 `VideoSurface::{attach_renderer(shared_ptr<IRenderer>), detach_renderer()}`。`DesktopWindow::Impl` 以强引用 `vulkan_renderer_owner`（声明于 `vulkan_swapchain` 之前）锁内拆 SwapChain/VkSurfaceKHR、锁外释放 owner，确保即使 `YACutEditor` 先于窗口析构，仍严格先销毁 SwapChain 再释放 `VkDevice`/`VkInstance`；macOS `DesktopVideoSurface` 对称持有 `attached_renderer_`。
  3. **100% 热 `retarget` 与末端回读**：`OpContext::output_descriptor()` 在 GPU 渲染器下始终产出 `native_texture`（零多余 staging 纹理池）；`VideoPipeline::attach_preview_sink(..., direct_gpu_passthrough)` 对非直通 `VideoSurface` 自动包裹 `ReadbackPresenterAdapter`；`YACutExporter::VideoCommitter` 与 `YACutGrabber::grab_locked()` 统一走 `IGpuContext::readback()`（Vulkan 使用独立 `readback_mutex` + 双槽 staging ring + layout 闭环还原；Metal 使用 UMA `getBytes:` 快路径 + 非 Shared blit staging 兜底）；`detach_target()` 完整保留 `shared_graph_` 与离屏 `renderer_`（绝不提前调 `reset_pools()` 伤及 `image_cache_`），超时 Reaper 路径严禁在调用线程提前 `detach_renderer()`。
- **决议与状态**：`✅ 已解决`（2026-12-14 分两笔提交落地并通过全量验证：`build/host` 512/512 无头单测通过、`build/preview` Release 编译及 516/516 单测通过，新增 `VulkanRenderer.ReadbackNativeTextureSupportsBgraRgbaAndStride`、`EditorPlayer.NonPassthroughSurfaceReceivesCpuReadbackOnFakeGpuRenderer`、`EditorPlayer.VulkanOffscreenHotRetargetPlayerGrabberExporter`、`Win32VulkanSurface.RendererOutlivesSwapchainWhenExternalOwnerDropsFirst` 回归测试）

---

### `ISSUE-22`（🟡 P1）：`YACutExporter` 通过 `BackendRegistry` 接入 `IVideoEncoder`

- **来源**：从 `ISSUE-18` 拆分的编码器后端专项。
- **涉及文件**：[exporter.cpp](../src/yacut/editor/exporter.cpp)、[video_encoder.hpp](../src/yacut/hal/video_encoder.hpp)、[backend_registry.hpp](../src/yacut/core/backend/backend_registry.hpp)
- **问题描述**：
  - `YACutExporter` 目前硬编码创建 `ffmpeg::FFmpegSoftVideoEncoder`（忽略 `BackendRegistry` 与 `ExportConfig::video.preferred_backend`），无法利用平台硬件编码器（VideoToolbox / MediaFoundation / MediaCodec 等），且无法按编码器输入能力决定是原生缓冲直通还是回读送编。
- **方案讨论**：_待讨论（与 `ISSUE-21` 离屏 GPU 导出协同设计）_
- **决议与状态**：`待讨论`

---

### `ISSUE-23`（🟢 P2）：新增面向 AI Agent 的 `yacut-cli` 命令行可执行目标

- **来源**：从 `ISSUE-20` 拆分的产品入口专项。
- **涉及文件**：[CMakeLists.txt](../CMakeLists.txt)、`apps/yacut_cli/`（待新建）
- **问题描述**：
  - `README.md` 定位本项目为「面向 AI Agent 的音视频剪辑工具 + CLI」，但当前 `apps/` 下仅有开发用桌面预览程序，尚无面向无头自动化调用的 `yacut-cli` 可执行目标。
- **方案讨论**：_待讨论（需定义首批子命令：`probe` / `validate` / `export` / `grab` / `extract`、结构化 JSON 输出格式、进度事件流与退出码规范）_
- **决议与状态**：`⏸️ 挂起`

---

### `ISSUE-24`（🟡 P1）：裸指针 / 裸引用与异步生命周期专项加固

- **详细审计文档**：[lifetime_and_pointer_audit.md](lifetime_and_pointer_audit.md)（含 `L-01`~`L-14` 逐项复核记录、线程契约准绳与四大架构禁区）
- **已确认线程契约**：
  1. 对外控制面（`YACutEditor` / `YACutPlayer` / `YACutExporter` / `YACutGrabber`）采用 **Thread-Compatible（外部串行同步）** 契约：并发调用属调用方 UB 不作修复；允许经外部屏障/互斥锁跨线程串行调用或移交所有权（回调内不得反抢外部锁）。
  2. 不假设宿主线程 == UI 线程：严防 UI 线程（Win32 `WndProc` / macOS AppKit 主线程）↔ 宿主/工作/收尸线程，以及引擎内部线程 ↔ 宿主线程间的 data race / race condition。
- **已落地修复（`L-01`~`L-14` 全部收口）**：
  - `L-01`（按外部串行同步契约关闭，修正 `editor.hpp` / `player.hpp` 注释）、`L-02`（`run_prewarm_loop` 补 `session.reset()`、`run_export_video_token` 补 `graph.reset()`）、`L-03`（`Exporter` 音视频 RAII `detach_sink` 守卫、`VideoPipeline` 释放顺序、`~Grabber::Impl()` 补 `deactivate()`）。
  - `L-04` / `L-05`：`Win32Window` 改 `shared_ptr<Impl>` 保活至 `WM_NCDESTROY` + 跨线程 `WM_CLOSE` + 清回调 + `atomic<bool> vulkan_attached`；`CocoaWindow` 析构先清回调、非主线程强捕获投递主队列。
  - `L-06`：全流程复审确认 `PacketPrefetcher::read_once` 已由 `SerialExecutor(io_exec_)` 串行哨兵兜住，无需污染 `IEncodedPacketSource&` 签名；同步修复重审挖出的 `RealClipDecodeSession::close()` 与并发 `abort_in_flight()` / `configure_decoder()` 无锁 UAF（`lifecycle_mutex_` + 三段式锁外等 IO/析构），并修复 `PacketPrefetcher::next/seek/flush` 跨 `co_await` 悬垂 `this->state_` 与漏判 `stopped`。
  - `L-07` / `L-08`：`VulkanGpuContext` / `MetalGpuContext` `~Impl()` 先停 `gpu_pool`；Vulkan 内部拆纯句柄壳 `shared_ptr<VkDeviceHolder>`（公有接口零变更）；Metal 新增 `CompletionTracker` RAII 排空全部 3 处 `addCompletedHandler`。
  - `L-09`：`CoroutineFramePool` 拆侵入式原子引用计数 `detail::FramePoolState`（仅借出态持引用，归还前先置空，零稳态堆分配、无循环引用）。
  - `L-10` / `L-11` / `L-12` / `L-13` / `L-14`：`VideoSurface` / `IAudioOutput` / `AssetOpener` / `Metrics` / `MetricsSink` 统一收敛为 `shared_ptr`；`AudioTrackDecoder::sources_` 改 `shared_ptr<const SourceTable>` 快照且 `AudioRequest` 移动传值；`run_on` 仅按值传 `TokenContext`、`PreviewSink` 名称移入 `PacerState`、`ClipDecoder::metrics_` 原子化；`VideoToolbox` 补 `WaitForAsynchronousFrames`、`CocoaSurface` 加锁、`CGDataProvider` 改 COW `shared_ptr` 缓冲；`TimerExecutor::run` 移出锁外析构回调。
- **挂起 / 待办余项**：
  1. ⏸️ **`SequenceSpec::compound_clips` 复合片段缓存裸指针**（`L-14` 余项，已并入 `ISSUE-09` 挂起）：`CompoundClipSpec` 内嵌裸 `const Timeline*` / `const EffectParams*`，待 `ISSUE-09` 启用复合片段与跨帧缓存时同步升级为 `std::shared_ptr<const ...>`。
  2. ⏸️ **Apple / macOS 平台改动实机编译与验证**（`L-05` / `L-08` / `L-13`）：`cocoa_window.mm`、`cocoa_surface.{hpp,cpp}`、`metal_gpu_context.{hpp,mm}`、`metal_color_convert_renderer.mm`、`metal_compositor_renderer.mm`、`videotoolbox_decoder.cpp` 在 Windows 下仅完成静态代码审查，待切 macOS 环境补做全量编译与单测验证。
  3. ⏸️ **可选清理**（`L-01` 余项）：`YACutPlayer::Impl` 中因控制面采用外部串行契约而已冗余的 `facade_mutex_` 后续可择机移除。
- **决议与状态**：`✅ 已解决（余项已挂起）`（2026-12-15 全部落地，Windows `build/host` + `build/preview` 0 error / 0 warning，全量单测 **525/525** 通过）
