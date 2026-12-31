# YACut 音视频双管线架构

**已落地架构：统一基于 `core::run_on` 协程执行治理，分离音视频的 typed 执行契约，音视频与各轨道各自独占独立容器读取器。**

> **当前架构总览**：`EditorPipeline` 作为音视频双管线的统一协调根（统一 `EpochBarrier`、时钟与生命周期管理）：
> - **视频管线 `editor::VideoPipeline`**（[video_pipeline.hpp](../src/yacut/editor/video_pipeline.hpp)）：采用 [render_plan_architecture.md](render_plan_architecture.md) 中的 `RenderPlan + render_plan_executor + ClipSessionManager + ClipDemuxer + ClipDecoder + PreviewSink / ExportSink` 架构；
> - **音频管线 `editor::AudioPipeline`**（[audio_pipeline.hpp](../src/yacut/editor/audio_pipeline.hpp)）：由 `AudioTrackDecoder` + `AudioMixer` + `RealtimeAudioSink / OfflineAudioSink` 经 `core::run_on` 组合执行。

> 本文同步反映当前已落地的 `VideoPipeline`、`AudioPipeline`、`EditorPipeline`、`RealClipDecodeSession` L1 会话自愈、`PlaybackClock` 运行中降级/重锚恢复，以及 iOS AudioQueue / macOS CoreAudio / Windows WASAPI / Linux ALSA 全平台音频弹性后端实现。

## 1. 方案选择

音频和视频可以放进同一条管线，也可以由 `EditorPipeline` 统一装配两条独立管线：

| 方案 | 必要改造 | 主要问题 |
| --- | --- | --- |
| 单一 AVPipeline | 把帧 Token 泛化为时间区间请求，把视频结果泛化为通用媒体结果 | 视频算子被迫感知音频载荷；帧与样本区间、背压与 Sink 语义混杂，容易退化成大量模式分支 |
| 独立 `VideoPipeline` + `AudioPipeline`（采用） | 统一 `core::run_on` 协程治理、`TokenContext`、`ExecStatus` 与 `EpochBarrier`，分别定义音视频请求、结果和 Sink | 需在会话层协调双管线代次切换与音画时钟同步 |

这里的独立不是复制两套调度实现：执行器切换、三道硬取消门、耗时打点（`Metrics` / `PhaseTimer`）、代次协调（`EpochBarrier`）与时钟同步全部复用公共核心原语；分离的是媒体载荷、执行粒度、线程池资源与终端 Sink 语义。

## 2. `EditorPipeline` 的含义

`EditorPipeline`（[editor_pipeline.hpp](../src/yacut/editor/editor_pipeline.hpp)）表示“一次编辑器会话的管线组合与控制协调根”，负责：

- 持有 `VideoPipeline` 与可选的 `AudioPipeline` 及其编译产物；
- 持有统一的 `EpochBarrier`，在每次代次突变时按固定阶段编排双管线复位；
- 透传 `compile(EditorContent)`、`abort_in_flight(bool permanent)` 与 `shutdown()`，按轨道类型把统一 `Timeline` 分发给视频管线和音频管线。

## 3. 复用治理原语，分离 typed 契约

公共执行治理原语与结果契约：

```cpp
// core/runtime/run_on.hpp — 统一协程治理（三道硬取消门 + Executor 切换 + PhaseTimer）
template <class Result, class TokenT, class Fn>
Task<Result> run_on(Executor& executor, const TokenT& token,
                    std::string_view metric_name, const Metrics* metrics, Fn fn);

// core/runtime/exec_result.hpp — 统一执行状态与错误码
enum class ExecStatus { ok, missing, no_material, failed, end_of_stream, end_of_file, skipped, cancelled };
enum class ExecError  { none, invalid_state, execution_failed };
```

公共控制面（[request.hpp](../src/yacut/core/runtime/request.hpp)）：

```cpp
struct TokenContext {
  TokenId id = 0;
  std::uint64_t epoch = 0;
  double speed = 1.0;
  OutputKind output_kind = OutputKind::playback;
  std::chrono::steady_clock::time_point deadline{};
  CancelView cancel;
  const IMediaClock* clock = nullptr;
  std::chrono::nanoseconds late_drop_threshold{0};
  bool immediate_present = false;
};
```

### 3.1 公共部分

- 协程执行治理：`core::run_on`（切线程前/醒来后/出站前三道 `CancelView` 硬取消检查 + `schedule_on`/`await_on` + `PhaseTimer` 分阶段耗时采集）；
- 统一结果契约：`ExecStatus` / `ExecError`、`PhaseSample::node`；
- 共享标识与控制原语：`TokenContext`、`TrackId`、`ClipId`、`AssetId`、`EpochBarrier`、`PlaybackClock`。

### 3.2 视频契约

`VideoToken`（[video_token.hpp](../src/yacut/core/runtime/video_token.hpp)）是纯值类型（不持有堆资源），表达一个帧时刻，包含 `TokenContext`、`timeline_ts`、`scrub`、`keyframe_only` 以及播放态迟到早停判断 `expired_for_playback()`。`VideoResult`（[video_result.hpp](../src/yacut/core/runtime/video_result.hpp)）只携带视频所需的 `ExecStatus`、`FrameRef` 与 `ExecError`。

视频由空槽背压驱动（`TokenAdmission` + `TokenPump`），经 `RenderPlan + execute_render_plan + RenderNodeEvaluator` 求值后：预览消费端在 `PreviewSink` 按 `TokenId` 保序并由 `TimerExecutor` 对齐主时钟节律上屏；离线导出在 `ExportSink` 按序提交给 `YACutExporter` 的编码/封装器。

### 3.3 音频契约

`AudioRequest` / `AudioResult`（[audio_request.hpp](../src/yacut/core/runtime/audio_request.hpp)）：

```cpp
struct AudioRequest {
  TokenContext context;
  SampleRange range;
  AudioFormat output_format;
  std::vector<TrackId> active_tracks;
  bool clip_plan = false;
  std::vector<AudioClipRequest> clips;
  float master_gain = 1.0F;
  bool master_muted = false;
};

struct AudioResult {
  ExecStatus status = ExecStatus::ok;
  AudioBlock samples;
  SampleRange range;
  ExecError error = ExecError::none;
};
```

音频按时间线样本区间推进（默认 20ms / 960 帧 @ 48 kHz 立体声），不携带 `FrameRef` 或图层样本。管线内部统一使用 planar float32；实时预渲染末端由 `RealtimeAudioSink` 转为 interleaved float32 写入无锁 SPSC 环缓，离线导出末端由 `OfflineAudioSink` 提交给 `IAudioCommitter`。

### 3.4 明确否决的两种实现

- **不使用 `std::variant<VideoResult, AudioResult>` 作为统一结果**：避免视频算子感知音频并引入模式分支。
- **不引入继承式静态拓扑骨架**：音视频全部直接通过 `core::run_on` 组合异步执行单元，零虚函数壳与静态拓扑包袱。

## 4. 总体结构

```mermaid
graph TD
  TR[Transport<br/>epoch 唯一权威] --> EB[EpochBarrier]
  PC[PlaybackClock<br/>Wall + Audio 自适应主时钟] -. 节律与早停基准 .-> VS

  subgraph PG[EditorPipeline：组合与协调根]
    EB
    VP[VideoPipeline<br/>pool 线程池]
    AP[AudioPipeline<br/>独立 audio_pool 线程池]
  end

  VP -->|视频帧 Token| VS[PreviewSink / ExportSink]
  AP -->|样本区间 AudioRequest| AS[RealtimeAudioSink / OfflineAudioSink]
  AS --> RB[SpscAudioRingBuffer 无锁环缓]
  RB --> DEV[IAudioOutput 实时设备回调]
  DEV -. 消费帧数 + device_latency .-> PC

  VP -->|按 ClipId 独立会话| VR[视频 MediaStreamReader<br/>音频流 AVDISCARD_ALL]
  AP -->|每音频轨独占| AR[音频 MediaStreamReader<br/>视频流 AVDISCARD_ALL]

  EB -. quiesce / position / reset / resume .-> VP
  EB -. quiesce / position / reset / resume .-> AP
```

当前视频执行路径（[video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)）：

```text
RenderPlan(纯数据微 DAG) → execute_render_plan(协程并发拉取) → RenderNodeEvaluator(ClipSessionManager + ClipDemuxer + ClipDecoder + IRenderer) → PreviewSink / ExportSink
```

当前音频执行路径（[audio_pipeline.cpp](../src/yacut/editor/audio_pipeline.cpp)）：

```text
AudioTrackDecoder(独占音频 Reader + SoftAudioDecoder + SampleConverter, run_on) → AudioMixer(run_on + when_all_on) → RealtimeAudioSink / OfflineAudioSink(run_on)
```

## 5. 独立 Reader 策略

音视频及各轨道之间**不共享** `MediaStreamReader`：多轨画中画、不同起点/倒放区间以及音视频并行预读若共用同一容器游标，会频繁争抢游标并引发大量物理 seek 放大。

因此实现上采用**独立 `MediaStreamReader` 隔离**：

- **视频侧**：`VideoPipeline` 经 `ClipSessionManager` 按 `ClipId` 懒激活、预热与复用专属视频 `MediaStreamReader`（`subscribed_kinds = video`，容器层对音频流置 `AVDISCARD_ALL`）+ `ClipDemuxer` + `ClipDecoder`；
- **音频侧**：`AudioPipeline` 的每条 `AudioTrackDecoder` 持有专属音频 `MediaStreamReader`（`subscribed_kinds = audio`，容器层对视频流置 `AVDISCARD_ALL`），且支持同轨多素材自动切源，对纯视频无音轨素材合法输出等长静音；
- **线程池物理隔离**：`EditorRuntime` 为音频单独分配 `audio_pool`（`"yacut-audio"`），与重算力视频软解/倒放/色转物理隔离，避免音频预渲染被视频饿死；
- **预取双重校验**：`PacketPrefetcher` 在入口和完成时均校验 `stopped / aborted / seeking / generation / epoch`，彻底避免旧事务污染缓存或析构后访问 `source`。

### 5.1 L1 硬解码会话失效自愈（`RealClipDecodeSession`）

移动端锁屏久置、系统休眠或驱动重置可能导致底层硬件解码会话被操作系统回收（如 Apple `VideoToolboxDecoder` 在 `VTDecompressionSessionDecodeFrame` 或回调中遇到 `kVTInvalidSessionErr` / `kVTVideoDecoderMalfunctionErr` 并返回 `ErrorCode::session_invalidated`）。[`src/yacut/editor/clip_decode_session.cpp`](../src/yacut/editor/clip_decode_session.cpp) 在 `RealClipDecodeSession` 中实现了对上层 0 感知的 L1 透明自愈：

1. **错误与帧元数据观测包装（`SessionDecodeObserver` + `SessionObservingDecoder`）**：
   - `RealClipDecodeSession` 使用内部 `SessionObservingDecoder` 包装 `hal::IVideoDecoder`（拦截 `configure` / `submit_packet` / `retrieve` / `signal_end_of_stream` / `flush`），将任意 `ErrorCode::session_invalidated` 记录至原子标志 `SessionDecodeObserver::session_invalidated`，同时在成功 `retrieve` 时记录最新帧元信息（`ObservedFrameMeta`）。
2. **有界两段式自愈（`recover_after_session_invalidated()`，每解码请求最多 1 次）**：
   - 当 `clip_decoder_->decode()` 返回 `ExecStatus::failed` 且观测到 `session_invalidated` 时，切至 `decode_exec_` 执行 `recover_after_session_invalidated()`（全程以 `active_epoch_ops_` / `RecoveryOpGuard` 纳入 `close()` 排空保护）：
     - **第 1 步（1× 硬件原地重建）**：对原 `active_decoder_` 重新调用 `configure(build_decoder_config())`（`VideoToolboxDecoder` 自动复用保留的 `preserved_parameter_sets_` / extradata）→ 执行 `reset_demux()` 清空旧预读缓冲、排空 `io_exec_` 并同步当前 `epoch` → `install_decoder(..., already_configured=true)` 重建 `ClipDecoder`（`require_keyframe_after_flush = true`）→ 从目标 `source_ts` 之前最近关键帧回溯重解并静默丢弃中间帧直至对齐目标帧；
     - **第 2 步（FFmpeg 软解保底降级）**：若硬件重建或二次解码依然失败，立即创建并配置 `ffmpeg::FFmpegSoftVideoDecoder`，清空 `decoder_backend_`，再次 `reset_demux()` + `install_decoder()` 从最近关键帧补解对齐目标 `source_ts`；成功后以 `ObservedFrameMeta` 更新 `decoded_width_ / decoded_height_ / layout_ / texture_kind_ / source_color_` 与 `SourceProbeCache`，并递增 `session_recovery_count_`。
   - 若请求期间收到取消或代次过期（`parent_token.cancelled() || parent_token.stale()`），立即返回 `ExecStatus::cancelled`，绝不拖延 Seek 或停播排空。

## 6. Epoch 协调、全链路打断与安全生命周期

`Transport` 是播放会话 `epoch` 的唯一权威（放入 `PlayerSession` 以保证 `CancelView` 生命周期覆盖全部在途协程）。

Seek、Stop 或重建触发时，播放器按以下顺序推进：

1. **停设备与停泵**：停止音频硬件回调，停止视频 `TokenPump`；
2. **发布新代次并全链路主动打断**：`transport_.stop/seek` 递增 `epoch` 使旧 `CancelView` 失效；触发 `PreviewSink` 唤醒与 `EditorPipeline::abort_in_flight()`（同时打断所有视频/音频 `MediaStreamReader::set_abort(true)` 与 `PacketPrefetcher::abort()`）；
3. **排空在途协程**：通过统一 RAII `InFlightGuard`（覆盖 `run_token`、`run_refresh`、`run_audio_block`）等待所有在途协程归零；运行期 Seek/Rebuild 排空超时直接返回 `ErrorCode::timeout`，绝不带病操作底层 Reader 或改图；停机拆除遇到极端驱动卡死超时时，转交独立后台回收线程等待归零后再安全拆除；
4. **`EpochBarrier` 四阶段复位**：`quiesce` → `position_sources`（各会话/轨道独立定位独占 Reader）→ `reset_local`（重置预取器、音频窗与环缓）→ `resume`（解除所有打断状态）；
5. **重新预热并恢复**：同步预填 160ms（8 块 × 20ms）音频环缓、重锚 `PlaybackClock`、启动音频设备与视频空槽泵。

不伪造 seek epoch 的操作：

- `pause` / `resume`：不推进 epoch；暂停时按当前权威主时钟播头经 `Transport::pause_at()` 冻结；
- `set_volume` / `set_mute`、渲染参数更新（`EffectParamsVersion`）：只影响后续请求，不触发 barrier。

## 7. 音频实时约束、AV Sync（`PlaybackClock`）与运行中降级自愈

`AudioPipeline` 的协程仅在 `audio_pool` 预渲染线程或离线导出线程运行。硬件设备回调（`YACutPlayer::Impl::audio_fill_callback`，位于 [player_audio.cpp](../src/yacut/editor/player_audio.cpp)）只读无锁 `SpscAudioRingBuffer`（默认容量 300ms / 14400 帧）、递增 `audio_.callback_ticks` 并上报消费帧数，严禁在回调内执行协程、FFmpeg、堆分配、加锁或日志 IO。

播放期通过统一自适应主时钟 **`PlaybackClock`**（[playback_clock.hpp](../src/yacut/core/runtime/playback_clock.hpp) / [playback_clock.cpp](../src/yacut/core/runtime/playback_clock.cpp)）实现 AV Sync 与运行中硬件断流兜底：

- **四态自动切换**：`wall`（无音频/纯视频）→ `audio_starting`（启动宽限 `audio_startup_grace = 80ms` 防首拍微跳）→ `audio_master`（以声卡消费样本为主时钟，回调间隙按上限 `kMaxAudioWallInterpolationNs = 50ms` 墙钟插值并扣除 `device_latency`，对齐蓝牙耳机等高延迟设备与声卡晶振）→ `audio_fallback`（若启动宽限超时或播放中硬件回调停滞超过 `audio_stall_threshold = 150ms`，无缝切回墙钟防冻屏）；
- **实时回调无锁上报**：`PlaybackClock::on_audio_consumed()` 使用 `std::unique_lock(..., std::try_to_lock)`；遇锁竞争时绝不阻塞实时音频线程，而是把样本数、时间戳与设备延迟暂存至原子槽（`pending_frames_` / `pending_tick_wall_ns_` / `pending_device_latency_ns_`），由下一次回调或 `snapshot()` / `mode()` 调用经 `flush_pending_locked()` 无损并入；
- **运行中音频断流墙钟降级与 C⁰ 平滑重锚恢复**（[`YACutPlayer::Impl::check_audio_clock_fallback()`](../src/yacut/editor/player_audio.cpp)）：
  - **断流降级（`audio_fallback_silent`）**：播放中当设备断开或挂起导致回调停滞超过 150ms，`PlaybackClock::latch_or_eval_fallback_locked()` 以 `max(seed_playhead_ns, last_reported_ns_)` 锁存墙钟锚点保证 **C⁰ 连续且单调不倒退**；驱动线程巡检检测到 `PlaybackClockMode::audio_fallback` 后记录 `fallback_tick_snapshot = audio_.callback_ticks`，更新 `silent_audio_fallback = true`，并在锁外发出 `RuntimeEvent{RuntimeEventKind::audio_fallback_silent, ErrorCode::audio_failed}`；
  - **硬件恢复重锚（`audio_recovered`）**：当底层音频后端重开设备成功、实时回调恢复推进（`audio_.callback_ticks > fallback_tick_snapshot`）时，`check_audio_clock_fallback()` 读取当前 `PlaybackClock::snapshot()` 播头并夹紧至 `[0, content_.duration]`，调用 `session_->clock.reset(anchor, cur.speed, cur.epoch, /*running=*/true, Clock::now(), /*audio_expected=*/true, fmt.sample_rate)` 完成 **C⁰ 无跳变重锚**、解除 fallback 锁存、清除 `silent_audio_fallback`，并在锁外发出 `RuntimeEvent{RuntimeEventKind::audio_recovered, ok}`；
- **统一时间基准**：视频 `PreviewSink` 节律呈现、后半段过期早停、驱动线程 `skip_to` / 自然结束判定、`pause()` 冻结落点与 UI `snapshot()` 播头全部读取同一个 `PlaybackClock`；
- **片尾延迟排空**：音频预渲染抵达 `content_.duration` 后置 `audio_.eos`，硬件回调继续按拉流帧数把硬件缓冲中剩余的 `device_latency` 样本推完到扬声器出口，避免片尾提前截断。

## 8. 伴随音频、变速、静音与分段倒放

- **视频轨默认伴随音频**：草稿中的视频轨只要 `volume > 0`（未静音），会自动作为音频源参与 `AudioPipeline`，天然跟随视频片段的 `speed` 与 `reversed`；独立音频轨与视频伴随音频共享 `AudioMixer` 混音，支持 `volume`、`fade_in`、`fade_out`。
- **工作采样率**：音频引擎默认统一重采样到 `48000 Hz, 2ch`（通过 `AudioPipelineConfig::output_format` 可配置；素材本身同格式时跳过重采样）。
- **静音保时钟**：`set_mute(true)` 不断开音频设备，由 `AudioMixer` 输出等长全 `0.0f` 静音块，声卡晶振继续驱动 `AudioMediaClock`，取消静音时音画零跳变。
- **有界滑窗倒放（Chunked Reverse Window）**：音频倒放采用 **2 秒正向解码滑窗**（`kReverseWindowDuration = 2s`，48kHz stereo float32 约 768 KB，恒定内存 `< 2 MB`）+ **100ms AAC MDCT 预热**（`kDecoderPrerollMargin = 100ms`），支持任意时长素材流畅倒放且消除切窗/seek 爆音，不再依赖停播期全量预解大缓存。
- **变速与保音高（Signalsmith Stretch `TimeStretcher`）**：已接入 MIT 许可头文件库 **Signalsmith Stretch + Signalsmith Linear**（替代早期自研 WSOLA，封装于 [time_stretcher.hpp](../src/yacut/core/dsp/time_stretcher.hpp) / [time_stretcher.cpp](../src/yacut/core/dsp/time_stretcher.cpp)），支持 `0.1x–8.0x` 多声道流式保音高变速、STFT 延迟精确补偿与零漂移分数采样累加，并在 [audio_pipeline.cpp](../src/yacut/editor/audio_pipeline.cpp) 中通过 `Clip::preserve_pitch = true`（默认开启）接入：实时预览选用 `presetCheaper`，离线导出选用 `presetDefault`，`> 8.0x` 极高速倍率自动静音；当 `preserve_pitch == false` 时回退为线性插值变速变调重采样。

## 9. 平台音频输出弹性与当前落地状态

公共 `core/editor/pipeline` 严格保持零平台 SDK 依赖；各已落地平台均在 `hal::IAudioOutput` 契约下具备断连/休眠自愈能力（均在彻底失败时干净停摆并交由 `PlaybackClock` 平滑切入墙钟静音，绝不空转拖死主时钟）：

- **iOS（`IosAudioOutput`）**：已落地 [ios_audio_output.hpp](../src/yacut/platform/ios/ios_audio_output.hpp) / [ios_audio_output.mm](../src/yacut/platform/ios/ios_audio_output.mm)（3×20ms `AudioQueue` + 内置 Apple `AudioConverter` 重采样 + 5ms 淡入防爆音 + 软膝限幅）与 Metal `IosVideoSurface`；经 `ObserverGate` 监听 `AVAudioSessionInterruptionNotification`、`AVAudioSessionRouteChangeNotification`（处理 `OldDeviceUnavailable` 与硬件采样率变更）与 `AVAudioSessionMediaServicesWereResetNotification`（`mediaserverd` 重启后销毁旧队列、重配 `AVAudioSession` 并 5ms 淡入重建重启），`start()` 失败亦自动原地重建重试 1 次。
- **macOS（`DesktopAudioOutput` / CoreAudio）**：已落地 [coreaudio_output.hpp](../src/yacut/platform/macos/coreaudio_output.hpp) / [coreaudio_output.cpp](../src/yacut/platform/macos/coreaudio_output.cpp)（3×15ms `AudioQueue`）与 AppKit/Metal 预览窗口；监听 `kAudioHardwarePropertyDefaultOutputDevice` 实时刷新硬件延迟（`Latency + SafetyOffset + BufferFrameSize`），休眠唤醒或声卡热插拔导致 `AudioQueueStart` 失败时原地重建队列重试 1 次。
- **Windows（`DesktopAudioOutput` / WASAPI）**：已落地 [wasapi_audio_output.hpp](../src/yacut/platform/windows/wasapi_audio_output.hpp) / [wasapi_audio_output.cpp](../src/yacut/platform/windows/wasapi_audio_output.cpp)（40ms 共享模式事件驱动，COM 生命周期封闭于单音频线程）与 Win32/Vulkan 预览输出面；检测 `AUDCLNT_E_DEVICE_INVALIDATED` / `AUDCLNT_E_SERVICE_NOT_RUNNING` 后彻底释放旧 COM 接口并按 `{50, 150, 300}ms` 有界退避重试 3 次重枚举默认端点（期间响应 `stop`/`close` 立即中断），重试耗尽或连续 5 次错误后干净退出活跃态交由墙钟静音兜底。
- **Linux（`LinuxAlsaAudioOutput` / ALSA）**：已落地 [alsa_audio_output.hpp](../src/yacut/platform/linux/alsa_audio_output.hpp) / [alsa_audio_output.cpp](../src/yacut/platform/linux/alsa_audio_output.cpp)（动态 `dlopen` `libasound.so.2`，支持 float32 自动回落 `S16_LE` 且预分配 `s16_buf_` 零音频线程堆分配）与平台后端注册（[linux_backends.hpp](../src/yacut/platform/linux/linux_backends.hpp) / [linux_backends.cpp](../src/yacut/platform/linux/linux_backends.cpp)）；写循环显式处理 `-EINTR`、`-EPIPE`（`snd_pcm_prepare`）、`-ESTRPIPE`（休眠恢复：最多 50 次 × 10ms 轮询 `snd_pcm_resume`，失败回落 `snd_pcm_prepare`）与 `-ENODEV` / `-EBADFD`（关闭句柄并按 `{50, 150, 300}ms` 有界退避重开 3 次，失败退出线程交由墙钟静音兜底）。
- **Android（`AAudioOutput` / AAudio）**：已落地 [aaudio_audio_output.hpp](../src/yacut/platform/android/aaudio_audio_output.hpp) / [aaudio_audio_output.cpp](../src/yacut/platform/android/aaudio_audio_output.cpp)（API 26+ 低延迟共享模式 Float32 + I16 回退、软膝 `tanh` 限幅与 5ms 淡入，独立恢复线程处理 `AAUDIO_ERROR_DISCONNECTED` 断连重开与墙钟静音兜底）。
- **OHOS**：已建立目录与契约预留，将在相同 `IAudioOutput` / `IVideoDecoder` / `IRenderer` 契约下接入原生后端（`OHAudio` / `AVCodec Kit` 等）。
- **离线导出**：`AudioPipeline` 支持构造注入或热切换 `IAudioCommitter` 挂载 `OfflineAudioSink`（常规导出送 `AudioCommitter`，断点续导送 `PcmStagingCommitter` 写无损 f32 `audio.pcm` 后单次连续编码），音频编码器位于 [audio_encoder.hpp](../src/yacut/ffmpeg/audio_encoder.hpp)。

## 10. 相关文档

- [跨平台生命周期与恢复设计](lifecycle_and_recovery_design.md)：L1–L4 恢复模型、`suspend` / `resume_player` / `replace_surface` / `trim_memory` 与断点续导设计。
- [视频渲染图架构](render_plan_architecture.md)：`RenderPlan`、`render_plan_executor`、`run_on` 与 `ClipSessionManager`。
- [离线导出架构](export.md)：共享前端、`ExportSink`、编码、`ffmpeg::Muxer` 与 Segment-Checkpoint 断点续导。
- [协程与执行器](coroutine_executor.md)：`Task<T>`、`Executor` 与 `run_on` 治理模型。
- [生命周期与指针安全审计](lifetime_and_pointer_audit.md)：所有权、并发锁序、通知观察者与停机排空不变量审计。
- [下一阶段工作重点](next_priorities.md)：近期高优演进计划（Agent 剪辑 Skill、内置运行期 Shader 编译、审片台热重载与遮罩层）。
