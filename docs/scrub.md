# YACut Scrub：拖动式 Seek 的会话控制、取消、解码与上屏策略

> **基线日期**：2026-12-17  
> 本文基于当前仓库真实实现，说明播放器连续拖动进度条（scrub）时的端到端运行时机制：外部 API 与高频事件合并、双层代次取消、`ScrubPlanner` 与 `ClipDecoder` 的顺序续解 / 关键帧跳转 / 缓存命中路径、`ClipSessionManager` 预热抑制与冷却复用、`PreviewSink` 直通上屏、Apple Metal 突发拖动显存控制、基准实测数据及当前边界限制。阅读前建议先了解 [render_plan_architecture.md](render_plan_architecture.md) 的视频渲染管线与 [timeline.md](timeline.md) 的时间映射。

## 核心源码索引

| 层级 | 文件 | 职责 |
| --- | --- | --- |
| 取消与代次 | [cancel_view.hpp](../src/yacut/core/runtime/cancel_view.hpp) | `CancelView` 双层原子取消判据（`stale()` / `cancelled()`） |
| 代次权威与传输 | [epoch_source.hpp](../src/yacut/core/runtime/epoch_source.hpp) / [epoch_source.cpp](../src/yacut/core/runtime/epoch_source.cpp)、[transport.hpp](../src/yacut/core/runtime/transport.hpp) / [transport.cpp](../src/yacut/core/runtime/transport.cpp) | `EpochSource` 与 `Transport::scrub_advance` / `scrub_settle` / `seek` |
| 请求与结果 | [request.hpp](../src/yacut/core/runtime/request.hpp)、[video_token.hpp](../src/yacut/core/runtime/video_token.hpp)、[video_result.hpp](../src/yacut/core/runtime/video_result.hpp) | `SeekAccuracy`、`ScrubHint`、`TokenContext`、`VideoToken`、`VideoResult::pts` |
| 关键帧索引 | [keyframe_index.hpp](../src/yacut/core/runtime/keyframe_index.hpp) / [keyframe_index.cpp](../src/yacut/core/runtime/keyframe_index.cpp) | 只读有序关键帧索引（`at_or_before` / `first_after` / `nearest`） |
| 播放器控制面 | [player.hpp](../src/yacut/editor/player.hpp) / [player.cpp](../src/yacut/editor/player.cpp) / [player_scrub.cpp](../src/yacut/editor/player_scrub.cpp) | `YACutPlayer::begin_scrub / scrub_to / end_scrub`、`ControlChannel` 事件合并、驱动线程调度与 `do_begin_scrub / do_scrub_step / do_end_scrub` |
| 管线与会话定位 | [video_pipeline.hpp](../src/yacut/editor/video_pipeline.hpp) / [video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp)、[clip_decode_session.hpp](../src/yacut/editor/clip_decode_session.hpp) / [clip_decode_session.cpp](../src/yacut/editor/clip_decode_session.cpp) | `set_scrub_hint`、80ms 预热节流、`RealClipDecodeSession::can_continue_sequentially` / `position_for_epoch` |
| 解码策略与执行 | [scrub_planner.hpp](../src/yacut/pipeline/scrub_planner.hpp) / [scrub_planner.cpp](../src/yacut/pipeline/scrub_planner.cpp)、[clip_decoder.hpp](../src/yacut/pipeline/clip_decoder.hpp) / [clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp) | `ScrubPlanner` 策略决策、`ClipDecoder` 零解码缓存命中 / 同 GOP 续解 / 极速关键帧 / RESEEK 恢复 |
| 会话池与预热 | [clip_session_manager.hpp](../src/yacut/pipeline/clip_session_manager.hpp) / [clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp) | 5 态解码会话池、`keyframe_scrub_mode` 预热抑制、`cooldown` 防抖与同源过户 |
| 预览汇点 | [preview_sink.hpp](../src/yacut/core/runtime/preview_sink.hpp) / [preview_sink.cpp](../src/yacut/core/runtime/preview_sink.cpp) | 播放态主时钟节律模式 vs 暂停/Scrub 态 `immediate_present` 直通上屏 |
| Apple GPU 显存 | [metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm) | `CVMetalTextureCache` 10ms 过期上限 + 周期 Flush，抑制高频 Scrub 显存尖峰 |
| 基准与单测 | [bench_playback_scrub.cpp](../benchmarks/src/bench_playback_scrub.cpp)、[scrub_planner_test.cpp](../tests/unit/scrub_planner_test.cpp)、[INDEX.md](../benchmarks/reports/INDEX.md) | S1/S2/S3 端到端 Scrub 压测与性能基线快照 |

---

## 1. 产品语义与对外 API

### 1.1 Scrub 与普通 Seek 的语义差异

| 场景 | 触发方式 | 对旧帧 / 在途工作的处理 | 对落点精度的期望 | 结束后的传输态 |
| --- | --- | --- | --- | --- |
| 普通播放 `seek()` | 单次跳转 | `Transport::seek()` 推进 `epoch` 并抬高 `floor` 硬取消旧帧 | 精确解码到目标时刻 | 保持原状态（播中续播，暂停则刷新单帧） |
| 连续拖动 `scrub_to()` | 高频 UI 拖动（如 60–120Hz） | `ControlChannel` O(1) 合并为最新目标；每步 `scrub_advance()` 软推进代次，并保护同 GOP 解码状态与 `FrameReorderBuffer` 缓存 | 由 `ScrubOptions::accuracy` 决定（默认 `exact`，显式指定可切 `keyframe`） | 保持在 Scrub 会话态（音频与播放泵停止） |
| 松手收敛 `end_scrub()` | pointer-up | `scrub_settle()` 抬高 `floor` + `seek()` 精确落定 | 强制一次 `exact` 精确定帧 | 停在暂停态（引擎不记录也不自动恢复拖动前播放态） |

### 1.2 `YACutPlayer` 公开接口

在 [player.hpp](../src/yacut/editor/player.hpp) 中，Scrub 会话与播放态完全正交：

```cpp
enum class ScrubAccuracy : std::uint8_t {
  auto_velocity = 0,  // 当前实现解析为 exact（见 §3.2 说明），慢拖/同 GOP 自动走顺序续解
  exact,              // 强制精确帧解码
  keyframe,           // 仅解码目标前最近 1 个关键帧（最快）
};

struct ScrubOptions {
  ScrubAccuracy accuracy = ScrubAccuracy::auto_velocity;
};

class YACutPlayer {
 public:
  core::Status begin_scrub();
  core::Status scrub_to(std::chrono::nanoseconds position, ScrubOptions options = {});
  core::Status end_scrub(std::optional<std::chrono::nanoseconds> final_position = std::nullopt);
};
```

- **`begin_scrub()`**：同步提交命令到驱动线程；若当前在播放，先执行 `do_pause()` 停音频与播放泵，再 `transport_.seek(clamped)` 抬高硬取消下限并排空残留播放任务，进入 `scrubbing_ = true`（重复调用幂等）。
- **`scrub_to(position, options)`**：**非阻塞 O(1)**，仅持短锁将目标钳制到 `[0, duration]` 并覆盖 `ControlChannel` 合并槽（`scrub_pending = true`），唤醒驱动线程后立即返回；不排队也不阻塞 UI 线程。
- **`end_scrub(final_position)`**：同步提交命令到驱动线程；若未显式传入 `final_position`，自动采用尚未消费的合并目标（或 `last_scrub_target_`），执行 `scrub_settle()` + `seek()` + 一次默认精度（`ScrubHint{active=false, exact}`）的 `refresh_frame()`，最终停在暂停态。

---

## 2. 双层取消：`stale` 与 `cancelled`

### 2.1 `CancelView` 与 `EpochSource`

`CancelView`（[cancel_view.hpp](../src/yacut/core/runtime/cancel_view.hpp)）仅保存指向 `EpochSource` 内部两个原子量的只读指针，按值拷贝零分配、无锁检查：

| 阈值 | 含义 | 判据 | 语义 |
| --- | --- | --- | --- |
| `current` | 最新目标代次 | `epoch < current` → `stale()` | 软过期：不是最新目标，但未硬取消 |
| `floor` | 硬取消下限（单调不减） | `epoch < floor` → `cancelled()` | 硬取消：必须在检查点停止工作且不得输出 |

`TokenContext` / `VideoToken` 在发放时捕获 `epoch` 快照与 `CancelView`：

```cpp
bool TokenContext::stale() const noexcept { return cancel.stale(epoch); }
bool TokenContext::cancelled() const noexcept { return cancel.cancelled(epoch); }
bool VideoToken::stale() const noexcept { return context.stale(); }
bool VideoToken::cancelled() const noexcept { return context.cancelled(); }
```

### 2.2 `EpochSource` 与 `Transport` 代次操作

| `EpochSource` 方法 | `Transport` 封装 | `current` | `floor` | 准入槽位 | 用途 |
| --- | --- | --- | --- | --- | --- |
| `advance()` | `scrub_advance(pos, at)` | `+1` | 不变 | 不失效 | 拖动中软推进目标：更新 `playhead_`，旧代次变 `stale` |
| `seek(admission)` | `seek(pos, admission, at)` | `+1` | 追到新 `current` | 批量失效旧槽位 | 普通播放 seek、从播放进入 scrub、以及 `end_scrub` 最终落定 |
| `settle(admission)` | `scrub_settle(admission, at)` | 不变 | 追到 `current` | 失效 `< current` 槽位 | 松手结算：作废早于当前代次的过程任务，不误伤当前代次 |
| `cancel_before(e, admission)` | 内部 / `stop()` | 不变 | 单调抬到 `e` | 失效 `< e` 槽位 | 容量驱逐、停机与会话终止 |

### 2.3 播放器 Scrub 状态机

```mermaid
stateDiagram-v2
  [*] --> Stopped
  Stopped --> Playing: play()
  Playing --> Paused: pause()
  Paused --> Playing: play()
  Playing --> Scrubbing: begin_scrub()\n先 pause + seek 排空旧播放任务
  Paused --> Scrubbing: begin_scrub()\n记录 last_scrub_target_
  Stopped --> Scrubbing: begin_scrub()
  Scrubbing --> Scrubbing: scrub_to() O(1) 合并\n驱动线程 do_scrub_step() + scrub_advance()
  Scrubbing --> Paused: end_scrub()\nscrub_settle() + seek(exact) + refresh_frame()
  Scrubbing --> Playing: play()\nclear_scrub_state()
  Scrubbing --> Stopped: stop()\nclear_scrub_state()
```

> 任何播控命令（`play()` / `pause()` / `seek()` / `stop()` / `rebuild()`）都会先调用 `clear_scrub_state()` 退出 Scrub 态并清空 `scrub_pending` 与 `scrub_history`。

---

## 3. 事件合并、速度采样与请求传递

### 3.1 `ControlChannel` 高频合并与速度窗口

在 [player.cpp](../src/yacut/editor/player.cpp)（`scrub_to()`）与 [player_scrub.cpp](../src/yacut/editor/player_scrub.cpp)（`do_scrub_step()`）中，宿主线程每次调用 `scrub_to()`：

1. 将目标位置钳制到 `[0, duration]`，写入单槽状态 `scrub_pending = true`、`scrub_target = clamped`、`scrub_options = options`；多次高频调用直接覆盖旧值，只保留最新目标。
2. 追加 `ScrubSample{steady_clock::now(), clamped}` 到 `scrub_history` 滑窗（保留最近 **150 ms**、最多 **64** 个样本），独立于解码耗时估算 UI 拖动速度：当窗口跨度 `ui_window_dt >= 40 ms` 时计算 `ui_velocity = ui_window_span / ui_window_dt`（目前用于 `YACUT_TRACE_SCRUB` 诊断观测）。
3. 驱动线程循环优先处理同步控制命令队列 `commands`；命令队列为空且 `scrubbing_ && scrub_pending` 时，原子取出最新 `scrub_target` 并将 `scrub_pending` 复位为 `false`，随后执行 `do_scrub_step()`。

### 3.2 `auto_velocity` 的当前语义决策

在 `YACutPlayer::Impl::do_scrub_step()`（[player_scrub.cpp](../src/yacut/editor/player_scrub.cpp)）中：

```cpp
const core::SeekAccuracy accuracy =
    (options.accuracy == ScrubAccuracy::keyframe) ? core::SeekAccuracy::keyframe
                                                  : core::SeekAccuracy::exact;
```

- **`auto_velocity` 当前不会因拖动速度自动降级到 `keyframe`**。实测表明在长 GOP 素材（如 4.17s/GOP）下，按速度自动切关键帧会导致 ±1 个 GOP 的明显画面跳变（草稿 10 拖动测试中 155 步偏差达 2.9–3.7s），体验代价大于收益。
- 因此默认 `auto_velocity` 与 `exact` 均走精确帧解码路径（配合同 GOP 顺序续解与缓存命中保持高响应）；需要极致吞吐的粗定位/缩略图扫掠时，由宿主显式传入 `ScrubAccuracy::keyframe`。

### 3.3 `ScrubHint` 与 `VideoToken` / `VideoResult`

在 [request.hpp](../src/yacut/core/runtime/request.hpp) 与 [video_token.hpp](../src/yacut/core/runtime/video_token.hpp) 中：

```cpp
enum class SeekAccuracy { exact, keyframe };

struct ScrubHint {
  static constexpr std::chrono::nanoseconds kMinTolerance = std::chrono::milliseconds{1};

  bool active = false;
  SeekAccuracy accuracy = SeekAccuracy::exact;
  std::int64_t timeline_direction = 1;  // 时间线轴方向：+1 前进，-1 后退（与片段倒放无关）
  std::chrono::nanoseconds tolerance = kMinTolerance;

  std::chrono::nanoseconds effective_tolerance() const noexcept;
  // 换算到源时刻轴：倒放片段的时间线前进对应源时刻后退。
  std::int64_t source_direction(bool clip_reversed) const noexcept;
};
```

- `VideoToken` 携带 `ScrubHint scrub`、`bool keyframe_only` 以及非播放抓帧专用容差 `tolerance_before / tolerance_after`（播放与 Scrub 路径恒为 0）。
- `VideoResult`（[video_result.hpp](../src/yacut/core/runtime/video_result.hpp)）已携带 `std::chrono::nanoseconds pts`，用于透传解码产出的实际源帧 PTS（在 `at_or_before` 命中或关键帧模式下可能早于请求目标）。

---

## 4. 单步 Scrub 与松手收敛时序

```mermaid
sequenceDiagram
  participant UI as 宿主线程
  participant CC as ControlChannel
  participant Drv as Player 驱动线程
  participant Tr as Transport/EpochSource
  participant VP as VideoPipeline/Barrier
  participant Dec as ClipDecoder
  participant Sink as PreviewSink

  UI->>CC: scrub_to(T1..Tk, opts) [O(1) 合并，仅保留 Tk]
  CC-->>Drv: signal 唤醒
  Drv->>Tr: scrub_advance(Tk) [epoch+1, floor 不变]
  Drv->>VP: sync_clock_and_drain() [重置时钟 + abort_in_flight(false)]
  Drv->>VP: set_scrub_hint(hint) + dispatch_prewarm(keyframe_scrub_mode)
  Drv->>VP: sync_epoch(epoch, Tk) [EpochBarrier::run -> position_sources]
  Note over VP: RealClipDecodeSession 用 ScrubPlanner::plan + KeyframeIndex<br/>决定同 GOP 免 seek 续解或物理 reposition
  Drv->>Dec: refresh_frame(token: immediate_present=true, scrub=hint)
  Dec-->>Sink: VideoResult(frame, actual_pts)
  Sink-->>Drv: 直通 presenter_.present() 完成

  UI->>Drv: end_scrub(T_final) [同步等待]
  Drv->>Tr: scrub_settle() [floor = current]
  Drv->>Tr: seek(T_final) [epoch+1, floor = new_epoch]
  Drv->>VP: drain_and_sync_epoch(epoch, T_final)
  Drv->>Sink: refresh_frame(exact, scrub.active=false, immediate_present=true)
  Drv-->>UI: 返回 Status（停在暂停态）
```

需要特别注意当前实现的一个关键并发契约：

- `do_scrub_step()` 在驱动线程上是**逐拍串行**执行的：先 `sync_clock_and_drain()` 排空上一拍，再 `sync_epoch()` 协调读取器定位，最后 `refresh_frame()` 同步等待该帧上屏（超时上限默认 `kDefaultRefreshTimeout = 2000 ms`）。
- 在该帧解码/渲染期间到达的所有新 `scrub_to()` 事件都在 `ControlChannel` 中被合并为最新单槽 `scrub_target`，待当前拍完成后立刻消费最新目标；因此**当前生产路径不会同时存在多个不同代次的并发在途 Scrub token**。

---

## 5. 关键帧索引、`ScrubPlanner` 与 `ClipDecoder` 双路径

### 5.1 关键帧索引（`KeyframeIndex`）

[keyframe_index.hpp](../src/yacut/core/runtime/keyframe_index.hpp) 为每条视频流提供只读有序索引（构建期支持严格递增 `add()` 或批量排序去重 `assign()`）：

- `at_or_before(pts)`：返回 `pts <= target` 的最近关键帧；目标早于首个关键帧或无索引时返回 `std::nullopt`。
- `first_after(pts)`：返回 `pts > target` 的首个关键帧。
- `nearest(pts)`：返回距离最近的关键帧（等距取更早项，保证确定性）。

### 5.2 `ScrubPlanner` 纯策略组件

[scrub_planner.hpp](../src/yacut/pipeline/scrub_planner.hpp) / [scrub_planner.cpp](../src/yacut/pipeline/scrub_planner.cpp) 将解码规划抽离为与解码器、容器、线程无关的纯策略：

| 配置字段（`ScrubDecodeConfig`） | 默认值 | 说明 |
| --- | --- | --- |
| `max_forward_frames` | `12` | 跨 GOP 时允许顺序续解的最大前向帧数；**同 GOP 内不受此限** |
| `max_decode_frames` | `10` | `ScrubPlan::frame_budget` 的单 token 帧数上限（约 0.17s@60fps） |
| `frame_duration` | `33,333,333 ns` | 将时间差折算为帧数的估计帧间隔（非正数钳制到 1ns） |

`ScrubPlanner::plan(token, target, index)` 的决策规则：
1. 若 `accuracy == SeekAccuracy::keyframe` 或 `target < *position_`（源轴后退）或尚无历史位置 → `ScrubSeekMode::keyframe` + `flush = true`，从 `index.at_or_before(target)` 起解（早于首关键帧取首关键帧并标记 `accuracy_degraded`，无索引取 `target` 并标记 `accuracy_degraded`）。
2. 若正向且存在历史位置，且 **同 GOP**（`at_or_before(*position_)->pts == at_or_before(target)->pts`）或 `forward <= frame_duration * max_forward_frames` → `ScrubSeekMode::sequential` + `flush = false`。
3. `frame_budget`：`keyframe` 精度固定为 `1`；`exact` 精度为 `min(frames_to_cover(target - start_pts), max_decode_frames)`。

`ScrubPlanner::on_frame(token, plan, decoded_pts, decoded_frames)` 定义了逐帧裁决（`keep_decoding` / `stop_and_return` / `stop_and_return_previous` / `budget_exhausted` / `cancelled`），已由 [scrub_planner_test.cpp](../tests/unit/scrub_planner_test.cpp) 完整单测覆盖。

### 5.3 生产路径协作：`RealClipDecodeSession` + `ClipDecoder`

在生产路径中，定位决策与帧解码分两层协同完成：

```mermaid
flowchart TD
  A["EpochBarrier::run -> RealClipDecodeSession::position_for_epoch"] --> B{"第 0 层：DecodeCursorSnapshot<br/>已解缓冲覆盖 source_ts?"}
  B -->|是且 IO/demux 正常| C["免 seek 续流<br/>continued_epoch_ = epoch"]
  B -->|否| D{"第 1 层：正向且流连续？<br/>调用 ScrubPlanner::plan()"}
  D -->|"sequential 且 !flush"| C
  D -->|"keyframe 或 flush 或倒放"| E["reset + 物理 reposition(epoch, source_ts)"]

  C --> F["ClipDecoder::decode_on_executor"]
  E --> F
  F --> G{"第 0 层：FrameReorderBuffer<br/>已覆盖 source_ts（非 keyframe 模式）?"}
  G -->|是| H["零解码查表返回<br/>scrub 时 prune_on_take=false"]
  G -->|否| I{"keyframe_mode?<br/>(keyframe_only 或 scrub.accuracy==keyframe)"}
  I -->|是| J["极速关键帧路径：扫描首个 is_key_frame 包<br/>flush -> submit 1 包 -> retrieve/drain -> flush -> 返回"]
  I -->|否| K{"同 GOP 免 flush 续解<br/>vs 远距前跳(>6 帧)/flush+seek"}
  K --> L["精确解码循环：at_or_before 选帧<br/>含 RESEEK 补解 / 越界回退 / 无索引 2s 退避"]
```

关键实现细节（[clip_decode_session.cpp](../src/yacut/editor/clip_decode_session.cpp) 与 [clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)）：

1. **第 0 层零解码缓存命中**：`ClipDecoder` 在进入解包循环前，先检查 `FrameReorderBuffer` 是否已覆盖 `source_ts`（容差 `kSelectionTolerance = 1 µs`）。**Scrub 模式下 `prune_on_take = false` 且 `prune_forward()` 被跳过**，刻意保留低处已解帧，避免来回小幅微调（往复拖）退化成重解整个 GOP。
2. **同 GOP 免 Flush 续解**：`RealClipDecodeSession::can_continue_sequentially()` 读取 `ClipDecoder::cursor_snapshot()` 并调用 `ScrubPlanner::plan()`；判定为 `sequential && !flush` 时保留热解码器 DPB 与预读包缓存（`demux_->continue_after_epoch()`），彻底省去 `decoder_->flush()` 与容器 seek。
3. **跨 GOP 远距前跳（`forward_keyframe_jump_frames = 6`）**：在精确模式的正向推进中，若 `keyframes->at_or_before(source_ts)` 距 `last_decoded_pts_` 超过 6 帧，则直接 `flush + seek` 跳过中间废帧；靠近 GOP 边界（≤ 6 帧）时直接顺序读过关键帧，避免 MP4 索引 DTS < PTS 导致 `AVSEEK_FLAG_BACKWARD` 错退回上一 GOP。
4. **极速关键帧路径（`keyframe_mode`）**：仅扫描并提交目标前最近的 **1 个** `is_key_frame` 包，必要时 `signal_end_of_stream()` 刷出单帧即返回，完全跳过 P/B 帧；返回前执行 `flush()` 并置 `have_epoch_ = false`，确保切回精确播放/抽帧时重建干净的解码段。
5. **异常与无索引兜底**：
   - 若本段已解过目标但缓冲里仅剩落后超过 `2 * frame_duration` 的旧帧（例如被预算淘汰），触发一次 `RESEEK` 重新定位补解；
   - 若 seek 后本段最早产出帧仍晚于目标（DTS/PTS 偏移），借助 `KeyframeIndex` 回退到前一个关键帧（无索引时退避 `max(8 帧, 500 ms)`）重 seek 一次；
   - 无容器关键帧索引（MPEG-TS / 缺 Cues 的 MKV / 缺 stss 的 MP4）且 `require_keyframe_after_flush` 开启时，若首包非关键帧，自动按 2s 步长最多回退 3 次兜底到 0 寻找前序 IDR。
6. **非参考帧丢包保护**：`skip_non_reference_when_behind`（H.264 `nal_ref_idc == 0` / HEVC SLNR 偶数 VCL 类型）**仅在普通播放态 `playback_mode` 启用**，Scrub 模式下关闭，防止破坏往复拖动时的缓存窗口。

---

## 6. 多片段会话管理与预热抑制（`ClipSessionManager`）

快速拖过包含数十个片段的时间线时，若不做会话池治理，会立刻引发文件句柄暴涨、解码器频繁创建销毁与预热风暴。[clip_session_manager.hpp](../src/yacut/pipeline/clip_session_manager.hpp) / [clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp) 通过 5 态生命周期与三级回收解决该问题：

| 状态 | 持有资源 | Scrub 期间行为 |
| --- | --- | --- |
| `cold` | 零资源 | 未触达片段零开销 |
| `warm_l0` | 仅打开容器与索引（不计入解码器软上限） | 远距交叠转场只开 L0 |
| `warm_l1` | 已 `configure_decoder()`（计入 `soft_max_decoders`，桌面默认 `0` 不限 / 移动默认 `12`） | `keyframe_scrub_mode = true` 时禁止新增投机 L1 |
| `active` | 当前帧正在解码（`in_flight > 0`） | 绝不淘汰，必达允许超发 |
| `cooldown` | 离开活跃区后的短暂保留（默认 `cooldown_ttl = 1500 ms`） | 防往复拖动反复开关解码器；支持同 `AssetId` 硬切零重开过户（`same_source_handoffs`） |

配合 [video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp) 的预热节流：
- **80 ms 步长节流 + 零目标短路**：`VideoPipeline::should_dispatch_prewarm()` 在方向与模式不变、且播头位移小于 `80 ms` 时直接跳过协程派发；
- **高速 Keyframe Scrub 预热抑制**：当 `do_scrub_step()` 处于 `SeekAccuracy::keyframe` 时，传入 `keyframe_scrub_mode = true`；`ClipSessionManager::sync_window()` 立刻停止投机 L1 预热，并在配置了 `soft_max_decoders > 0`（移动端默认 `12`，桌面端默认 `0` 不限）时按「未锁定最远 `warm_l1` → 最老非置顶 `cooldown`」将解码器总数压回软上限以内；
- **过站回收与闲置上限**：被大幅跳转越过的过站 `warm_l0 / warm_l1` 会话会被自动关闭，超出 `max_idle_cooldown_sessions` 的纯闲置 `cooldown` 会话按 LRU 裁剪。

---

## 7. 上屏策略（`PreviewSink`）

[preview_sink.hpp](../src/yacut/core/runtime/preview_sink.hpp) / [preview_sink.cpp](../src/yacut/core/runtime/preview_sink.cpp) 当前提供两种工作模式：

| 模式 | 触发条件 | 节律 / 截止时间 | 单调游标 | 使用场景 |
| --- | --- | --- | --- | --- |
| **直通模式** | `token.context.clock == nullptr` 或 `token.context.immediate_present == true` | 绕过主时钟节律等待；仍检查 `token.cancelled()` 与 `late(token)`（Scrub 设 `deadline = {}` 故不触发迟到跳过） | 不走待呈队列，直接调用 `presenter_.present()` | **Scrub 刷新（`refresh_frame`）**、暂停态 `seek()`、离线/单测 |
| **流水线节律模式** | `clock != nullptr && !immediate_present` | 按 `TokenId` 保序暂存，对队头用 `TimerExecutor` 短切片（上限 15ms，提前容差 1ms，上屏延迟补偿上限 10ms）卡点上屏；超时超过 `late_drop_threshold` 跳过追帧 | 同代次单调校验 `token.context.id > last_presented_id_` | 正常实时播放 |

Scrub 路径通过 `refresh_frame()` 构造 `immediate_present = true`、`deadline = {}` 的 `VideoToken`，经 `run_on` 切回 present strand 后在直通模式下立刻上屏；当 `direct_gpu_passthrough = false` 且底层为 GPU 渲染器时，`VideoPipeline::attach_preview_sink()` 会自动在末端套上 `ReadbackPresenterAdapter` 回读为 `cpu_buffer`。

---

## 8. 高频突发 Scrub 的 GPU 纹理缓存与显存控制

在 Apple Silicon（Metal + VideoToolbox 零拷贝 `CVPixelBuffer`）平台上，高频突发拖动（如 120Hz 连续触发数十次 `scrub_to`）曾在 `v1-baseline`（commit `25a5ada`）暴露出显著的瞬时显存尖峰：

- **根因**：`CVMetalTextureCache` 默认的纹理过期时间约为 1 秒。高频突发 Scrub 期间，短时间内大量历史 `CVPixelBuffer` 经 `CVMetalTextureCacheCreateTextureFromImage` 包装为 Metal 纹理；即便业务侧 `FrameRef` 已归还释放，未刷新的 `CVMetalTextureCache` 仍滞留数百 MB 的 IOSurface Metal 纹理映射，导致 `e2e_scrub_coalesce_burst_720p_gpu` 峰值 GPU 分配飙升至 **386.4 MB**（v1 报告中最高 399.6 MB）。
- **修复**（commit `e438b27`，见 [metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm)）：
  1. 创建 `CVMetalTextureCache` 时显式设置 `kCVMetalTextureCacheMaximumTextureAgeKey = @(0.01)`（**10 ms**），在保证在途帧与刚完成帧短窗口复用的同时及时老化历史映射；
  2. 在 `MetalGpuContext::import_texture()` 的 `platform_buffer` 路径中引入 `cv_cache_mutex` 串行化与周期性刷新：每导入 4 次（`(++impl_->cv_cache_ops & 3U) == 0U`）调用一次 `CVMetalTextureCacheFlush(impl_->cv_cache, 0)`，仅回收外部引用计数已归零的历史映射，不影响在途帧；
  3. 导入包装槽位由有界池 `imported_cv_pool`（容量 **32**）管理，`reset` 时显式 `CFRelease` 两个平面的 `CVMetalTextureRef` 并复位 `owner`；`clear_pools()` 在等待 GPU timeline 与 CPU `addCompletedHandler` 归零后再次执行全量 Flush。

---

## 9. 基准测试与实测数据（2026-12-17）

端到端 Scrub 压测定义在 [bench_playback_scrub.cpp](../benchmarks/src/bench_playback_scrub.cpp)（无头 GPU 直通 `HeadlessBenchSurface`，每次 `present()` 均 `wait_cpu(frame.sync())` 确保计入真实 GPU 完成耗时）：

- **S1 `e2e_scrub_keyframe_sweep_720p_gpu`**：正/反向跨 GOP 连续 12 步 `ScrubAccuracy::keyframe` 扫掠 + `end_scrub()` 收敛。
- **S2 `e2e_scrub_exact_seek_720p_gpu`**：8 个跨 GOP 非关键帧落点 `ScrubAccuracy::exact` 精确拖动 + `end_scrub()` 收敛。
- **S3 `e2e_scrub_coalesce_burst_720p_gpu`**：模拟高频突发拖动，每 4 ms 发送一次 `scrub_to(..., auto_velocity)` 共 60 次 + `end_scrub(5000ms)` 收敛。

### Apple M1 Max（Metal + VideoToolbox，Release `-O3`）实测对照

数据来源：[INDEX.md](../benchmarks/reports/INDEX.md) 与 [2026-12-17_baseline_macos-arm64-m1max-metal.md](../benchmarks/reports/2026-12-17_baseline_macos-arm64-m1max-metal.md)：

| Benchmark | `v1-baseline` (`25a5ada`)<br>Median / 吞吐 | `p0-cvcache-flush` (`e438b27`)<br>Median / 吞吐 | GPU Peak<br>(`v1` → `p0`) | 呈现遥测 (`p0`) |
| --- | --- | --- | --- | --- |
| `e2e_scrub_keyframe_sweep_720p_gpu` | 34.68 ms (346.0 steps/s) | 36.52 ms (328.6 steps/s, ~3.0 ms/步) | 47.7 MB → **33.08 MB** (-30.6%) | 13 / 12f *(含 `end_scrub`)*，0 掉帧，最大间隔 5.27 ms |
| `e2e_scrub_exact_seek_720p_gpu` | 149.31 ms (53.6 steps/s) | 148.81 ms (53.8 steps/s, ~18.6 ms/步) | 144.6 MB → **27.77 MB** (-80.8%) | 8 步跨 GOP 精确落点全命中 |
| `e2e_scrub_coalesce_burst_720p_gpu` | 306.77 ms (195.6 events/s) | 307.62 ms (195.0 events/s) | 386.4 MB → **30.42 MB** (-92.1%) | 51 / 60 事件合法合并上屏，0 掉帧，166.6 fps |

> 整进程结束态 `End GPU Alloc = 0.7 MB`，确认无纹理池或 IOSurface 泄漏。

---

## 10. 诊断与可观测性

- **时间轴全链路追踪**：设置环境变量 `YACUT_TRACE_SCRUB=1`（开关定义于 [debug_trace.hpp](../src/yacut/core/debug_trace.hpp)）后，[player.cpp](../src/yacut/editor/player.cpp)（`[scrub-to]`）、[player_scrub.cpp](../src/yacut/editor/player_scrub.cpp)（`[scrub-step]` / `[scrub-done]`）与 [clip_decoder.cpp](../src/yacut/pipeline/clip_decoder.cpp)（`[scrub-decode]`）会在统一墙钟毫秒轴上输出：
  - `[scrub-to]`：UI 事件到达时间与目标位置；
  - `[scrub-step]`：驱动线程采纳的目标、方向、`ui_velocity`、滑窗跨度与模式（`EXACT` / `KEYFRAME`）；
  - `[scrub-decode]`：解码实际落点 PTS、模式（`KEYFRAME` / `EXACT` / `RESEEK`）、单拍解帧数与探测次数；
  - `[scrub-done]`：单拍端到端上屏耗时与成功状态。
- **统计接口**：`VideoPipeline::total_reader_seeks()`、`VideoPipeline::total_decoder_flushes()` 与 `VideoPipeline::session_stats()`（`ClipSessionStats` 中的 `prewarm_hits` / `cooldown_hits` / `same_source_handoffs` / `evictions`）可用于定位误 seek、误 flush 与会话抖动。

---

## 11. 当前实施状态与已知限制

### 11.1 能力清单

| 能力 | 状态 | 说明 |
| --- | --- | --- |
| `CancelView` 双层取消、`EpochSource`、`Transport::scrub_advance / scrub_settle` | 已实现 | 完整单测覆盖 |
| `YACutPlayer::begin_scrub / scrub_to / end_scrub` 与 `ControlChannel` O(1) 事件合并 | 已实现 | 含 150ms 滑窗速度采样与 `YACUT_TRACE_SCRUB` |
| `SeekAccuracy` / `ScrubHint` / `VideoToken::scrub` / `VideoResult::pts` | 已实现 | 实际源帧 PTS 已随结果透传 |
| `KeyframeIndex`（排序去重、`at_or_before` / `first_after` / `nearest`） | 已实现 | 只读对数查询 |
| `ScrubPlanner` 纯策略（`plan` / `on_frame`）与 `RealClipDecodeSession` 接入 | 已实现 | 生产路径已接入 `plan()` 判定同 GOP 免 seek 续解 |
| `ClipDecoder` 第 0 层缓存命中、`keyframe_mode` 极速路径、同 GOP 续解与 RESEEK 兜底 | 已实现 | Scrub 态关闭 `prune_on_take` 保护往复微调窗口 |
| `ClipSessionManager` 5 态池、1500ms 冷却、同源过户与 `keyframe_scrub_mode` 预热抑制 | 已实现 | 配合 `VideoPipeline` 80ms 预热节流 |
| `PreviewSink` `immediate_present` 直通上屏 | 已实现 | Scrub 与暂停态 seek 共用 |
| Apple Metal `CVMetalTextureCache` 10ms 过期 + 周期 Flush | 已实现 | 突发 Scrub GPU 峰值下降 92.1%（386.4 → 30.4 MB） |

### 11.2 当前已知限制

1. **`auto_velocity` 不自动切换关键帧模式**：如 §3.2 所述，为避免长 GOP 素材出现 ±1 个 GOP 的画面跳变，`auto_velocity` 当前固定按 `exact` 执行；需要超高速粗定位时需由调用方显式指定 `ScrubAccuracy::keyframe`。
2. **驱动线程逐拍串行执行，尚未启用多代次重叠流水线 Scrub**：当前 `do_scrub_step()` 每拍先排空再同步等待 `refresh_frame()` 完成，事件合并发生在 `ControlChannel` 入口；因此 `ScrubPlanner::on_frame()` 的软过期（`stale()`）提前交帧与按 `max_decode_frames` 预算降级机制尚未接入 `ClipDecoder` 的精确解码循环（精确 Scrub 会按需解至目标或触发 `max_packets_per_token = 4096` 上限）。
3. **`PreviewSink` 无独立 `scrub` / `final` 模式与容差窗口过滤**：Scrub 上屏直接复用 `immediate_present = true` 直通路径，`ScrubHint::effective_tolerance()` 尚未在汇点侧做落点窗口校验（单拍串行模型下无需乱序拦截）。
4. **Scrub 专用 `Metrics` 计数器尚未接入**：`Metrics` 当前记录各阶段耗时（`WaitPhase`），尚无独立的 `scrub_requests` / `sequential_decodes` / `keyframe_seeks` / `superseded_decodes` / `avg_landing_drift` 计数指标；排查需结合 `YACUT_TRACE_SCRUB=1` 与 `VideoPipeline` / `ClipSessionStats` 统计。
5. **跨平台 Scrub 基准待补全**：macOS M1 Max（Metal）的 S1/S2/S3 耗时、显存与呈现遥测基线已完备；Windows（Vulkan + D3D11VA）与 Linux（Vulkan + NVDEC/VA-API）的 Scrub 专项基线数据待在对应宿主机复跑补录（见 [INDEX.md](../benchmarks/reports/INDEX.md)）。
