# DecodeSession 架构说明与代码审计报告

> **审计范围**：
> - 核心实现：`src/yacut/editor/clip_decode_session.hpp`、`src/yacut/editor/clip_decode_session.cpp`
> - 主要交互方：`src/yacut/editor/ops/clip_decode_op.cpp`、`src/yacut/pipeline/clip_session_manager.cpp`、`src/yacut/editor/render_node_evaluator.cpp`、`src/yacut/editor/media_grabber.cpp`、`src/yacut/pipeline/clip_demuxer.hpp`
>
> **用途**：梳理 `RealClipDecodeSession` 的职责、交互边界及潜在缺陷，供逐项人工核验问题是否真实存在并确定修复优先级。

---

## 一、DecodeSession 的功能与核心职责

`RealClipDecodeSession`（实现 `pipeline::IClipDecodeSession`）是编辑器中**按 `ClipId` 隔离的单片段视频解码会话**。它将“容器读取 → 预读解复用 → 硬件/软件解码 → 帧元数据装配”整条链路封装为一个可独立调度、可预热复用、可取消与自愈的对象。

### 核心职责

1. **资源隔离与装配**
   - 按依赖顺序持有：`MediaStreamReader` → `SessionPacketSource` → `ClipDemuxer` → `ClipDecoder`（外包 `SessionObservingDecoder` 监听硬解失效与首帧/运行期元数据）。
   - 若输入为 Lottie 矢量动画 JSON，走独立轻量分支，直接持有 `LottieAnimationDecoder`，不创建 FFmpeg/Demuxer 链路。
   - 每个会话绑定一条串行 `io_exec_` 与一条串行 `decode_exec_`，保证**同源交叠片段**（如引用同一 MP4 的转场或画中画）各自拥有独立游标，避免来回 seek 抖动。

2. **两阶段打开与后端选择（配合会话预热）**
   - `open_container()`（L0 阶段）：打开容器、解析分辨率/帧率/旋转/SAR/色彩/HDR 元数据（显式拒绝专有 Dolby Vision Profile 5）；优先命中 `SourceProbeCache`，未命中则通过 `probe_first_frame()` 创建单线程临时解码器试解首帧，确定 `decoder_backend_`、`decoded_width_`、`decoded_height_`、`layout_`、`texture_kind_`、`source_color_`。
   - `configure_decoder()`（L1 阶段）：构造正式多线程硬解/软解器、`ClipDemuxer` 与 `ClipDecoder`，进入可出帧状态。

3. **单帧解码与元数据装配**
   - `decode(op, token, metrics)`：执行负源时刻与尾部越界短路，将 `ClipDecodeOp` 转为 `ClipRequest` 交由 `ClipDecoder::decode()` 执行（复用 B 帧重排、倒放、长 GOP 预算与 Scrub 优化）。
   - `fill_meta(dst)`：向 `DynamicDecodedPacket` 填入 `texture_kind_`、`layout_`、尺寸、`source_color_`、`hdr_metadata_` 及显示几何（`rotation_cw` / `flip_horizontal` / `sar_scale`），供下游 `ColorNormalizeOp` 与 `CompositorOp` 使用。

4. **Epoch / Scrub 协同（免 Seek / 免 Flush 优化）**
   - 通过 `quiesce()`、`position_for_epoch()`、`set_inactive_epoch()`、`reset_local_for_epoch()`、`resume()` 与 `ScrubPlanner` 协同：
     - 目标帧已在重排缓冲内，或在同一 GOP 内可短距前向追帧 → 走**顺序续解**（仅推进 epoch，不 seek、不 flush）。
     - 跨 GOP、倒放或强制重定位 → 打断在途 IO，调用 `reader->seek()` 重定位。

5. **硬件解码器失效 L1 自愈**
   - `SessionObservingDecoder` 捕获 `ErrorCode::session_invalidated`（如切后台、GPU 设备重置），`decode()` 自动触发 `recover_after_session_invalidated()`：
     1. 原地 `configure()` 重建原硬解器并从最近关键帧追帧（有界 1 次）；
     2. 若仍失败，降级切换到 `FFmpegSoftVideoDecoder` 保底出帧。

6. **三段式安全关闭（`close()`）**
   - 阶段 1：持 `lifecycle_mutex_` 置 `closing_ = true` 并打断 `packets_` / `demux_`；
   - 阶段 2：锁外等待 `io_exec_` 排空，再等待 `active_epoch_ops_ == 0`；
   - 阶段 3：锁内移出全部成员指针，锁外按依赖逆序析构。

---

## 二、与其他模块的交互方式

```mermaid
flowchart TB
    subgraph Control["控制面（播放 / Seek / Scrub / 导出）"]
        VP["VideoPipeline / EpochBarrier"] --> RNE["RenderNodeEvaluator"]
        RNE -- "quiesce / position_for_epoch\nset_inactive_epoch / reset_local_for_epoch\nresume / abort_in_flight" --> Session
    end

    subgraph Pool["会话池与预热"]
        CSM["ClipSessionManager"] -- "open_container (L0)\nconfigure_decoder (L1)\non_handoff_to_clip / close" --> Session
    end

    subgraph Data["渲染图数据面"]
        Op["ClipDecodeOp (eval_clip_decode)"] -- "acquire_active()" --> CSM
        Op -- "decode() / fill_meta()" --> Session
        Op -- "DynamicDecodedPacket" --> Color["ColorNormalizeOp / CompositorOp"]
    end

    subgraph Grab["独立抓帧路径"]
        MG["MediaGrabber"] -- "直接持有并驱动\n(绕过 ClipSessionManager)" --> Session
    end

    Session["RealClipDecodeSession"] --> Cache["SourceProbeCache\n(同源首帧探测缓存)"]
    Session --> IO["io_exec_\nMediaStreamReader + ClipDemuxer"]
    Session --> Dec["decode_exec_\nClipDecoder + IVideoDecoder"]
    Dec --> Reg["BackendRegistry\n(硬解 / FFmpeg 软解)"]
```

### 四条主要交互边界

| 交互方 | 文件位置 | 交互方式与职责 |
| :--- | :--- | :--- |
| **`ClipSessionManager`** | `src/yacut/pipeline/clip_session_manager.cpp` | 管理会话生命周期状态机（`cold → warm_l0 → warm_l1 → active → cooldown → close`）；通过 `op_context.cpp` 工厂创建 `RealClipDecodeSession`；同源硬切空闲会话时通过 `on_handoff_to_clip()` 零重开过户。 |
| **`ClipDecodeOp`** | `src/yacut/editor/ops/clip_decode_op.cpp` | 渲染图求值视频节点：`acquire_active(clip_id, asset_id)` 拿 `ActiveGuard` → 处理 `overflow_policy`（`freeze_edge` / `loop`）→ `sess->decode()` → `sess->fill_meta(*pkt)` 输出 `DynamicDecodedPacket`。 |
| **`RenderNodeEvaluator` / `EpochBarrier`** | `src/yacut/editor/render_node_evaluator.cpp` | 切 Epoch / Seek / Scrub 时遍历会话池依次调用 `quiesce()` → `position_for_epoch()`（非活跃片段调 `set_inactive_epoch()`）→ `reset_local_for_epoch()` → `resume()`；同时汇总 `reader_seeks()` / `decoder_flushes()`。 |
| **`MediaGrabber`** | `src/yacut/editor/media_grabber.cpp` | 绕过 `ClipSessionManager` 与完整渲染图，直接 `std::make_shared<RealClipDecodeSession>`，复用 `open_container / configure_decoder / quiesce / position_for_epoch / reset_local_for_epoch / decode / fill_meta` 完成单帧或批量抓帧（批量准入深度 `kMediaGrabBatchAdmissionCapacity = 4`）。 |

---

## 三、审计发现清单（待逐项核验）

> 核心风险集中在**数据面（并发 `decode()` + `fill_meta()`）**、**控制面（`position_for_epoch()` / `abort_in_flight()`）** 与 **生命周期面（`close()` + 内部 `recover` 替换解码器）** 三条路径在同一 `RealClipDecodeSession` 上交汇时的同步缺口。

---

### P0（高危：潜在 UAF / 数据竞争 / 悬垂指针）

#### [ ] `DS-01`：`decode()` 未受 `lifecycle_mutex_` 与生命周期计数保护，与 `recover_after_session_invalidated()` / `close()` 并发存在 UAF 与标志覆盖

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:709-746`（`decode()`）
  - `src/yacut/editor/clip_decode_session.cpp:787-801`（`install_decoder()` 销毁 `old_cd`）
  - `src/yacut/editor/clip_decode_session.cpp:627-677`（`close()`）
- **问题分析**：
  1. `decode()` 全程无锁访问 `clip_decoder_`（L709 判空、L716 `cursor_snapshot()`、L728 `set_metrics()`、L741 `co_await clip_decoder_->decode(...)`），且未递增 `active_epoch_ops_`。
  2. `ClipSessionManager::acquire_active()` 允许同一 `clip_id` 存在多个并发 `in_flight` 请求（如批量抓帧 `MediaGrabber` 准入深度为 4、播放器前瞻管线）。若帧 A 触发 `session_invalidated` 进入 `recover_after_session_invalidated()`，`install_decoder()` 会执行 `old_cd = std::move(clip_decoder_); old_cd.reset();`，而此时帧 B 可能正在入口读取或挂起在旧 `ClipDecoder` 上，造成 **Use-After-Free**。
  3. L740–L743 使用共享原子 `decode_observer_->session_invalidated` 做 `store(false)` / `exchange(false)`：若帧 A 与帧 B 重叠执行，帧 B 入口的 `store(false)` 会抹掉帧 A 刚写入的 `session_invalidated = true`，导致 L1 硬解恢复静默漏触发。
- **人工核验要点**：
  - 确认同一 `RealClipDecodeSession` 上是否允许并发进入 `decode()`（检查 `MediaGrabber` 批量任务与 `Player` lookahead 并发度）。
  - 确认 `close()` 是否可能与尚未返回或尚未切离的 `decode()` 协程重叠（例如 `ClipSessionManager::~Impl()` 或强制淘汰场景）。
- **建议修复**：
  - 将 `clip_decoder_` 改为 `std::shared_ptr<pipeline::ClipDecoder>`，在 `decode()` 入口加锁拷贝引用并挂接生命周期计数；
  - 或在 `decode()` 入口先 `co_await core::schedule_on(decode_exec_)`，保证 `decode()` 与 `recover_after_session_invalidated()` 在 `decode_exec_` 上严格串行，同时按单次 decode 局部化失效判定。

---

#### [ ] `DS-02`：软解降级写回元数据与 `fill_meta()` / `active_decoder_backend()` / `layout()` 存在数据竞争

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:856-883`（`recover_after_session_invalidated()` 写回元数据）
  - `src/yacut/editor/clip_decode_session.cpp:892-906`（`fill_meta()`）
  - `src/yacut/editor/clip_decode_session.hpp:148-149`（`layout()`、`active_decoder_backend()`）
- **问题分析**：
  1. L870–L878 无锁改写 `decoded_width_`、`decoded_height_`、`layout_`、`texture_kind_`、`source_color_`；而 `fill_meta()` 与 `layout()` 均无锁读取这些字段。
  2. L861 在 `lifecycle_mutex_` 下执行 `decoder_backend_.clear()`，但 `active_decoder_backend()` 无锁直接返回 `std::string_view{decoder_backend_}`，存在 `std::string` 数据竞争以及 `string_view` 悬垂风险。
- **人工核验要点**：
  - 检查 `active_decoder_backend()`、`fill_meta()`、`layout()` 是否会被诊断/统计线程或并发解码线程在运行期调用。
- **建议修复**：
  - `decoded_width_`、`decoded_height_`、`layout_`、`texture_kind_`、`source_color_`、`decoder_backend_` 的所有读写统一受 `lifecycle_mutex_` 保护；
  - `active_decoder_backend()` 改为加锁后按值返回 `std::string`。

---

#### [ ] `DS-03`：`video_keyframes()` 解锁后返回指向 `reader_` 内部的裸指针

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:1129-1132`（`video_keyframes()`）
  - 调用方：`src/yacut/editor/ops/clip_decode_op.cpp:74`、`src/yacut/editor/media_grabber.cpp:181`
- **问题分析**：
  - `video_keyframes()` 在 `lifecycle_mutex_` 保护下检查 `reader_ != nullptr` 并返回 `&reader_->video_keyframes()`，但函数返回即释放锁；若此后并发发生 `close()` 销毁 `reader_`，调用方持有的 `const core::KeyframeIndex*` 将变成悬垂指针。
- **人工核验要点**：
  - 确认 `eval_clip_decode` 持有 `ActiveGuard` 期间，是否存在外部路径（如 `ClipSessionManager` 析构或外部 `close()`）可并发销毁 `reader_`。
- **建议修复**：
  - 改为值语义查询方法（如 `std::optional<std::chrono::nanoseconds> last_keyframe_before(pts)`）或以 `std::shared_ptr<const core::KeyframeIndex>` 暴露。

---

### P1（中危：生命周期竞争 / 逻辑缺陷 / 缓存污染）

#### [ ] `DS-04`：`configure_decoder()` 硬解创建失败静默回退软解，未同步更新 `decoder_backend_` / `texture_kind_` / `layout_`

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:594-598`
- **问题分析**：
  - 若 `open_container()`（或 `SourceProbeCache`）选定了硬件后端（如 `d3d11va` + `texture_kind_ = d3d11_texture` + `layout_ = nv12`），而在 `configure_decoder()` 时 `create_video_decoder()` 返回 `nullptr`（例如硬解并发实例上限耗尽或设备临时失败），代码直接回退创建 `FFmpegSoftVideoDecoder`，但未更新 `decoder_backend_`、`texture_kind_` 与 `layout_`。
  - 后续 `fill_meta()` 会把软件解码产出的 CPU `yuv420p` 帧误标为硬解纹理格式，导致下游 `ColorNormalizeOp` 解包异常或崩溃。
- **人工核验要点**：
  - 确认多轨高并发硬解超限时 `create_video_decoder()` 是否可能返回 `nullptr`，以及下游 `ColorNormalizeOp` 是否依赖 `DynamicDecodedPacket::kind` 和 `layout` 路由处理。
- **建议修复**：
  - 回退 `FFmpegSoftVideoDecoder` 时清空 `decoder_backend_`、将 `texture_kind_` 置为 `hal::TextureKind::cpu_buffer`，并在首帧解码回调中按实际产出帧同步校正 `layout_` / `decoded_width_` / `decoded_height_` / `source_color_`。

---

#### [ ] `DS-05`：`SourceProbeCache` 缓存键缺失 `prefer_platform_buffer_` 与文件变更维度，且瞬态降级会永久污染全局缓存

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.hpp:97-105`
  - `src/yacut/editor/clip_decode_session.cpp:513-526`、`src/yacut/editor/clip_decode_session.cpp:880-883`
- **问题分析**：
  1. `SourceProbeCache` 仅按 `path` 索引，未区分 `prefer_platform_buffer_`（GPU 零拷贝 vs CPU Buffer）；若预览（GPU）与导出/抓帧（CPU）共享同一缓存实例，会直接命中错误的 `texture_kind` / `layout`。
  2. 同路径文件在磁盘上被替换后不会失效。
  3. `recover_after_session_invalidated()` 降级软解后直接 `probe_cache_->store(path_, ...)` 覆盖全局缓存，导致一次瞬态 GPU 重置/切后台后该路径在后续所有会话中永久锁死软解。
- **人工核验要点**：
  - 检查 `SourceProbeCache` 实例的实际共享范围（是否在同一 `Editor` 内同时服务于 `Player`（GPU）与 `Exporter`/`Grabber`（CPU））。
- **建议修复**：
  - 缓存 Key 至少包含 `(path, prefer_platform_buffer)`（可选附加文件 `size`/`mtime`）；
  - 瞬态 `session_invalidated` 降级仅作用于当前会话，不盲目覆写全局 `SourceProbeCache`。

---

#### [ ] `DS-06`：`can_continue_sequentially()` 第 0 层缓冲命中条件与注释矛盾，导致 Scrub 期间多余 seek/flush

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:980-985`
- **问题分析**：
  - 注释明确写明：“目标已在已解缓冲内。解码器可纯查表返回，不 flush / 不 seek / 不推进 demux，因此 IO 中断、demux 耗尽、预算淘汰过都不影响命中——它们只约束‘能否继续解码’。”
  - 但实际条件为 `if (buffer_covers(cur, request.source_ts) && !reader->io_interrupted() && !demux->stream_dropped())`。高速 Scrub 刚打断 IO 后，`io_interrupted()` / `stream_dropped()` 为 `true`，即使目标帧已存在于重排缓存内，仍会被迫走全量 `reposition + seek + flush`。
- **人工核验要点**：
  - 检查 `ClipDecoder::decode()` 在 `buffer_covers` 命中时是否确实完全不触碰 `demux`/`reader`（以及随后帧是否会在下一次 epoch 正确处理 `stream_dropped()`）。
- **建议修复**：
  - 若 `ClipDecoder` 查表命中不依赖 `demux`/`reader`，移除这两个多余判断；若确实依赖（例如为了避免同一 epoch 后续帧读到不连续流），则修正注释并明确语义。

---

#### [ ] `DS-07`：`position_for_epoch()` 末尾与 `close()` 存在 abort 覆写竞争；且 `close()` 未等待 `decode_exec_`

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:1080-1087`（`position_for_epoch()`）
  - `src/yacut/editor/clip_decode_session.cpp:136-169`（`SessionPacketSource::seek/flush/adopt_epoch/reposition`）
  - `src/yacut/editor/clip_decode_session.cpp:635-666`（`close()`）
- **问题分析**：
  1. `position_for_epoch()` 在 L1081 检查 `closing_` 并释放 `lifecycle_mutex_` 后，再于 L1086 调用 `packets->reposition()`；若 `close()` 恰好切入其间，`reposition()` 内的 `reader_.set_abort(false)` 会清除 `close()` 刚设置的 abort 标志，使 `close()` 阻塞在 `reader_.seek()` 上。`SessionPacketSource::seek()` / `flush()` 同样无条件调用 `reader_.set_abort(false)`。
  2. `close()` 仅排空 `io_exec_`，未排空 `decode_exec_`；且若 `close()` 在 `io_exec_` 或 `decode_exec_` 线程上被误调用，会与 `sync_wait(yield_executor)` 或 `lifecycle_cv_.wait(active_epoch_ops_ == 0)` 发生自死锁。
- **人工核验要点**：
  - 检查是否有可能从执行器线程间接触发 `ActiveGuard` 析构或 `close()`。
- **建议修复**：
  - 为 `SessionPacketSource` 增加不可逆的 `closed_` 标志（`close()` 置位后，`clear_abort` / `adopt_epoch` / `reposition` / `seek` / `flush` 均不再清除 abort 并直接返回 `cancelled`）。

---

### P2（低危 / 边界与健壮性）

#### [ ] `DS-08`：`decode()` 尾部越界短路与 `ClipDecodeOp` 的 `loop` 溢出策略存在联动缺口

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:714-727`
  - `src/yacut/editor/ops/clip_decode_op.cpp:80-92`
- **问题分析**：
  1. `duration_` 取自容器头总时长；对于头时长偏短或含非零起始 PTS 的文件，若首次直接 seek 到尾部（此时 `last_decoded_pts` 尚未推进到尾帧），`op.source_ts >= duration_` 会提前返回 `EOS`，截断合法尾帧。
  2. 触发该前置短路时未进入 `ClipDecoder::decode()`，`cur.exhausted` 保持 `false`，导致 `clip_decode_op.cpp:80` 中 `EdgeOverflowPolicy::loop` 的二次夹取分支（依赖 `cur.exhausted && cur.last_decoded_pts.has_value()`）不会生效。
- **人工核验要点**：
  - 用音轨略长于视频轨或头时长偏短的素材测试 `EdgeOverflowPolicy::loop` 与 `freeze_edge`。

---

#### [ ] `DS-09`：`probe_first_frame()`、`open_container()` 与 `recover_after_session_invalidated()` 的若干健壮性细节

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:358-401`（`probe_first_frame()`）
  - `src/yacut/editor/clip_decode_session.cpp:423-426`（`open_container()`）
  - `src/yacut/editor/clip_decode_session.cpp:829-835`（`recover_after_session_invalidated()`）
- **问题分析**：
  1. `probe_first_frame()` 中 `submit_packet()` 若返回 `not_ready`（硬解输入队列满）直接 `break` 放弃该候选后端；且 `container_eof` 后只 `retrieve()` 1 次，可能漏掉需多次 drain 才吐首帧的解码器。
  2. `open_container()` 入口无锁读取 `reader_` / `lottie_` 且未先检查 `closing_`，若会话已关闭仍会白做文件打开与首帧探测。
  3. `recover_after_session_invalidated()` 在 L830 先对 `current_hw_decoder->configure()` 重配，再在 L833 通过 `install_decoder()` 销毁旧 `ClipDecoder`；顺序上应先 `reset_demux()` 并卸下旧 `ClipDecoder`，再重配底层硬解器。

---

## 四、建议核验与修复顺序

1. **第一批（先核验并修复 P0：`DS-01`、`DS-02`、`DS-03`）**：先消除并发 `decode` / `recover` / `close` 下的 UAF、元数据 data race 与悬垂指针。
2. **第二批（核验并修复 P1：`DS-04`、`DS-05`、`DS-07`、`DS-06`）**：补齐回退元数据同步、`SourceProbeCache` Key、`SessionPacketSource` 永久关闭锁存，并确认 `buffer_covers` 的真实语义。
3. **第三批（按需收敛 P2：`DS-08`、`DS-09`）**：结合实际测试素材补齐边界处理。
4. **配套单测/压测**：
   - 并发 `decode()` + 注入 `session_invalidated` 触发硬解重配/软解降级；
   - `position_for_epoch()` 与 `close()` 并发竞态；
   - `configure_decoder()` 硬解创建失败回退软解后的 `fill_meta()` 正确性验证。
