# DecodeSession 架构说明与代码审计报告

> **审计范围**：
> - 核心实现：`src/yacut/editor/clip_decode_session.hpp`、`src/yacut/editor/clip_decode_session.cpp`
> - 主要交互方：`src/yacut/editor/ops/clip_decode_op.cpp`、`src/yacut/editor/ops/op_context.cpp`、`src/yacut/editor/ops/color_normalize_op.cpp`、`src/yacut/pipeline/clip_session_manager.cpp`、`src/yacut/pipeline/packet_prefetch.cpp`、`src/yacut/pipeline/clip_decoder.cpp`、`src/yacut/pipeline/clip_demuxer.cpp`、`src/yacut/pipeline/frame_reorder.cpp`、`src/yacut/editor/render_node_evaluator.cpp`、`src/yacut/editor/media_grabber.cpp`、`src/yacut/editor/player_scrub.cpp`、`src/yacut/editor/editor.cpp`、`src/yacut/ffmpeg/media_stream_reader.cpp`、`src/yacut/ffmpeg/d3d11va_video_decoder.cpp`、`src/yacut/ffmpeg/linux_hw_video_decoder.cpp`、`src/yacut/core/executor/thread_pool_executor.cpp`、`src/yacut/hal/video_decoder.hpp`
> - **基线版本**：`9da9edbfd`（2026-12-25）
> - **配套重构设计**：[decode_session_refactor_design.md](decode_session_refactor_design.md)
>
> **文档结构**：
> - 第一～二节：架构职责与跨模块交互边界（已对照源码修正现状描述）；
> - 第三节：保留首轮审计报告（**审计 A：`DS-01`–`DS-09`**）原文；
> - 第四节：第二轮跨层实证审计报告（**审计 B：`EB-01`–`EB-11`**，已修正源码函数名与机制定性偏差）；
> - 第五节：第三轮深度穿透复核（**审计 C：`CB-01`–`CB-04` 新增漏检缺陷 + 对原合并修复方案的高危陷阱纠偏**）；
> - 第六节：三轮审计逐项对比与真伪核验总表；
> - 第七节：修正后的最终修复方案、设计红线与逐项实证决策清单。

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
   - `configure_decoder()`（L1 阶段）：设计意图是完成解码器配置进入可出帧预热态；**但当前源码实现仅构造了 `IVideoDecoder` 空壳包装器、`ClipDemuxer` 与 `ClipDecoder`（传入 `already_configured = false`），真正的系统编解码会话初始化 `IVideoDecoder::configure()` 仍推迟到首帧 `ClipDecoder::decode()` 执行**（详见第五节 `CB-03`）。

3. **单帧解码与元数据装配**
   - `decode(op, token, metrics)`：执行负源时刻与尾部越界短路，将 `ClipDecodeOp` 转为 `ClipRequest` 交由 `ClipDecoder::decode()` 执行（复用 B 帧重排、倒放、长 GOP 预算与 Scrub 优化）。
   - `fill_meta(dst)`：向 `DynamicDecodedPacket` 填入**会话级缓存字段**（`texture_kind_`、`layout_`、尺寸、`source_color_`、`hdr_metadata_`）及显示几何（`rotation_cw` / `flip_horizontal` / `sar_scale`），供下游 `ColorNormalizeOp` 与 `CompositorOp` 使用（注：未逐帧读取 `hal::DecodedFrame` 自带元数据，是 `DS-02`/`DS-04`/`EB-01`/`CB-01` 的共同架构根因）。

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

## 三、首轮审计发现清单（审计 A：`DS-01`–`DS-09`，原文保留）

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

## 四、第二轮独立源码实证审计（审计 B：`EB-01`–`EB-11`）

> **审计方法**：以 `RealClipDecodeSession` 为中心，向下穿透 `PacketPrefetcher` / `ClipDemuxer` / `ClipDecoder` / `MediaStreamReader`，向上穿透 `ClipSessionManager` / `ClipDecodeOp` / `OpContext` / `RenderNodeEvaluator` / `YACutPlayer`，所有条目均基于源码精确行号与真实调用链核实。
>
> **既有 TSan 测试基线**（`build/tsan`，审计时全部通过，但尚未覆盖以下高危竞态路径）：
> - `ClipSessionManager.*`：11/11 PASS
> - `LifecycleDecodeSelfHeal.*`：3/3 PASS
> - `EngineSmokeExportGrab.ClipSessionManagerHighContentionEvictAbortAndAcquire`：PASS
> - `EngineSmokeExportGrab.RealClipDecodeSessionConcurrentCloseAndAbortStress`：PASS

---

### P0（高危：崩溃 / 类型混淆 / Use-After-Free）

#### [ ] `EB-01`：硬解→软解回退的确定性类型混淆崩溃与元数据 Data Race

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:850-888`（`recover_after_session_invalidated()` 第 2 步软解降级）
  - `src/yacut/editor/clip_decode_session.cpp:594-600`（`configure_decoder()` 硬解创建返回 `nullptr` 回退）
  - `src/yacut/editor/clip_decode_session.cpp:892-906`（`fill_meta()`）、`src/yacut/editor/clip_decode_session.hpp:148-149`（`layout()`、`active_decoder_backend()`）
- **实证分析**：
  1. **确定性（非竞态）类型混淆**：`recover_after_session_invalidated()` 在 L864 已通过 `install_decoder(soft_decoder, true)` 永久安装 `FFmpegSoftVideoDecoder`，但 L870 仅在 `if (soft_res.status == core::ExecStatus::ok)` 时更新 `decoded_width_`、`decoded_height_`、`layout_`、`texture_kind_`、`source_color_`。一旦该次 `soft_res` 返回 `cancelled` 或 `end_of_stream`（如恢复期间用户拖动或切帧），会话此后永久输出软解 CPU YUV 帧（`CpuYuvFrame`），而 `texture_kind_` 仍停留在 `platform_buffer`、`layout_` 停留在 `nv12`。下一帧 `fill_meta()`（`clip_decode_op.cpp:123`）会把 `platform_buffer` 标签贴到 CPU 载荷上，下游 GPU `import_texture` 解引用为原生句柄直接崩溃/UB。
  2. **`configure_decoder()` 同类静默回退**：L594–598 当 `create_video_decoder(backends_, decoder_backend_, false)` 返回 `nullptr`（例如多轨高并发超出硬解实例上限）时直接创建 `FFmpegSoftVideoDecoder`，未清空 `decoder_backend_`、未更新 `texture_kind_`/`layout_`，触发完全相同的类型混淆。
  3. **元数据跨线程 Data Race**：L873–879 无锁写回 `decoded_width_` 等字段，与无锁 `fill_meta()` / `layout()` 竞争；L861 持锁 `decoder_backend_.clear()`，与无锁返回 `std::string_view(decoder_backend_)` 的 `active_decoder_backend()` 竞争且存在 `string_view` 悬垂风险。

---

#### [ ] `EB-02`：并发 `decode()` / `position_for_epoch()` 期间替换销毁 `clip_decoder_` 导致 UAF 与恢复漏触发

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:709-746`（`decode()`）
  - `src/yacut/editor/clip_decode_session.cpp:787-801`（`install_decoder()`）
  - `src/yacut/editor/clip_decode_session.cpp:1022-1045`、`972`（`position_for_epoch()` → `can_continue_sequentially()`）
- **实证分析**：
  1. `clip_decoder_` 为 `std::unique_ptr<pipeline::ClipDecoder>`。`ClipSessionManager::acquire_active()` 允许同一 `clip_id` 并发多个 `in_flight` 帧（前瞻管线、批量抓帧），但 `decode()` 无锁解引用 `clip_decoder_` 且跨 `co_await` 持有旧对象的 `this` 与 `execution_lock_`。当帧 N 触发 `recover_after_session_invalidated()` → `install_decoder()` 执行 `old_cd.reset()`（L801）时，正在挂起等待 `old_cd->execution_lock_` 的帧 N+1 发生 **UAF**。
  2. `position_for_epoch()`（L1031）在 `lifecycle_mutex_` 内拷贝裸指针 `ClipDecoder* decoder = clip_decoder_.get()` 后即释放锁；递增 `active_epoch_ops_` 只能挡住 `close()`，**挡不住** `install_decoder()` 销毁旧 `ClipDecoder`，导致 L972 `decoder->cursor_snapshot()` 触发 **UAF**。
  3. L740–743 共享单一原子标志 `decode_observer_->session_invalidated`：并发帧 N+1 入口的 `store(false)` 会抹掉帧 N 刚置位的 `true`，导致硬解自愈静默漏触发，或两帧同时进入并发恢复。

---

#### [ ] `EB-03`：`close()` 在 `PacketPrefetcher::seek()`/`flush()` 期间跳过 `io_exec_` 排空导致 UAF，且与 `arm()` 存在断言竞态

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:643-677`（`close()`）
  - `src/yacut/pipeline/packet_prefetch.cpp:328-375`（`seek()`）、`377-420`（`flush()`）、`163-210`（`arm()` / `read_once()`）
- **实证分析（已修正定性）**：
  1. `close()` 仅在 `demux_->in_flight() > 0` 时设置 `need_yield = true` 并执行 `core::sync_wait(yield_executor(io_exec_))`（L644–649）。
  2. **真实 Release UAF 路径**：`PacketPrefetcher::seek()`（L346–353）与 `flush()`（L395–402）切换至 `io_executor` 调用 `state->source->seek()/flush()` 时，**完全没有递增 `state->in_flight`**（仅设置了 `state->seeking = true`）。若在途 `seek()`/`flush()` 期间触发 `close()`，`demux_->in_flight()` 可为 `0`，`close()` 直接跳过排空并析构 `packets_`（即 `state->source`）与 `reader_`，造成 `io_exec_` 线程解引用悬垂指针 **UAF**。
  3. **Debug 断言崩溃路径（纠偏原 UAF 表述）**：`PacketPrefetcher::arm()`（L178–185）在锁内执行 `state->in_flight += start` 后释放锁，再于锁外循环 `dispatch_on(*state->io_executor, read_once(...))`。当 `io_exec_` 正在执行上一轮 `read_once -> arm()` 时，外部线程 `close()` 调 `yield_executor(io_exec_)` 会抢先将 `yield` 协程排入 `SerialExecutor` 队列（早于 `arm()` 循环尚未投递完的剩余 `read_once`）。`yield` 先返回唤醒 `close()` 后，会直接触发 L670 `assert(demux->in_flight() == 0)` **Debug 断言崩溃**（注：Release 下因 `read_once` 按值持有 `shared_ptr<State>` 且在 L195 持锁校验 `state->stopped` 后直接 `co_return`，不会解引用 `state->source`，但 `seek()`/`flush()` 在 L367/L412 仍会在 `stopped` 状态下访问 `*state->consumer_executor`）。

---

### P1（中危：资源泄漏 / 串画 / 跨线程 Data Race）

#### [ ] `EB-04`：`ClipSessionManager::sync_window()` `warm_l0 → warm_l1` 升级被取消/切代时泄漏会话预算与跨草稿滞留

- **代码位置**：
  - `src/yacut/pipeline/clip_session_manager.cpp:524-529`、`558-561`、`620-662`
  - `src/yacut/pipeline/clip_session_manager.cpp:695-710`（`clear_idle()`）、`724-755`（`retain_and_rebind_sessions()`）
- **实证分析（已结合 `CB-03` 修正）**：
  - 当 `sync_window()` 升级已有 `warm_l0` 会话（`need_new_session == false`）时，将 `target.clip_id` 加入 `opening_clips`（L559），导致并发的 `clear_idle()` / `retain_and_rebind_sessions()` 跳过该条目但递增 `impl_->generation`。
  - 随后 L620 `session->configure_decoder()` 成功（当前代码下已分配 `ClipDemuxer` + `ClipDecoder` + 空壳解码器对象；待修复 `CB-03` 真 L1 预热后则已持有真实 OS 硬解句柄），进入 L627 `if (cancel.cancelled(epoch) || impl_->generation != start_generation)`：因仅检查 `if (need_new_session)`（L629），既未在切代/换草稿（`generation != start_generation`）时关闭移除该旧条目，也未在普通取消时将 `entry.state` 更新为 `warm_l1`。
  - 该条目此后**滞留为 `warm_l0` 状态却持有已装配的 L1 对象（修复 `CB-03` 后为真实硬解器）**：不被 `open_decoders_locked()` 计入软上限预算、不被 `evict_one_locked()` 驱逐、不被 `gc_expired()` 回收，甚至在换草稿删除该片段后仍残留在会话池中。

---

#### [ ] `EB-05`：`ClipSessionManager::acquire_active()` 在 `in_flight > 0` 时换源会复用到旧素材会话（串画）

- **代码位置**：
  - `src/yacut/pipeline/clip_session_manager.cpp:225-258`
  - 顶层可达触发入口：`src/yacut/editor/editor.cpp:695-702`（`target_ == EditorTarget::grabber` 异步批处理运行期调用 `editor.load()`）
- **实证分析**：
  - L227 仅在 `entry.asset_id != asset_id && entry.in_flight == 0` 时淘汰旧会话；若旧素材仍有在途解码（`entry.in_flight > 0`），条件为假并落入 `else` 分支（L240），递增 `entry.in_flight` 后把**旧 `asset_id` 的解码会话**直接返回给新素材请求，导致渲染出旧素材画面。
  - 注：`YACutPlayer::Impl::do_rebuild()`（`player.cpp:786-800`）换草稿前会先 `drain` 至 `in_flight == 0`，不会触发；但 `YACutEditor::load()` 在 `target_ == EditorTarget::grabber` 且后台 `grab_batch_async()` 正在运行（4 槽 `in_flight > 0`）时，未校验 `grabber_->batch_running()` 即直接调用 `shared_pipeline_->compile(next)`，可从顶层真实触发该串画缺陷。

---

#### [ ] `EB-06`：跨线程 Data Race — `MediaStreamReader::stats().seek_count` 非原子读写 & `do_scrub_step()` 中 `dispatch_prewarm` 早于 `sync_epoch` 竞态

- **代码位置**：
  - `src/yacut/ffmpeg/media_stream_reader.hpp:139`、`src/yacut/ffmpeg/media_stream_reader.cpp:227, 811, 847, 896` vs `src/yacut/editor/clip_decode_session.cpp:1113-1116`
  - `src/yacut/editor/player_scrub.cpp:58, 104-109`（`YACutPlayer::Impl::do_scrub_step()`）
- **实证分析（已修正函数名与竞态后果）**：
  1. `ReaderStats::seek_count` 是普通非原子 `std::uint64_t`：`PacketPrefetcher::seek()/flush()` 在 `io_exec_` 线程（仅持 `SessionPacketSource::mutex_`）自增它，而 `RealClipDecodeSession::reader_seeks()` 在控制/统计线程仅持 `lifecycle_mutex_` 读取它，两把锁不互通，构成标准 C++ Data Race。
  2. `YACutPlayer::Impl::do_scrub_step()` 在 L98 刚排空旧任务（`prewarm_in_flight == 0`），却在 L104 先向 `runtime_.prewarm` 异步投递 `dispatch_prewarm(...)`（调用 `sync_window()`），随后 L107 才在驱动线程执行 `sync_epoch()`（`EpochBarrier::run`）。若后台 `sync_window()` 升级某个 `warm_l0 → warm_l1` 恰好穿插在 `EpochBarrier` 的 `position_sources`（见 `demux_ == nullptr` 跳过 `reader_.seek`）与 `reset_local`（见刚发布的 `demux_ != nullptr` 而调用 `reset_after_reposition` 误置 `positioned_ = true`）之间，随后的 `ClipDecoder` 会误判 `already_repositioned == true` 跳过 seek，被迫从文件 `0s` 起顺序硬解数百帧追赶目标时刻。

---

### P2（低危：策略缺陷 / 边界鲁棒性 / 内存增长）

#### [ ] `EB-07`：`acquire_active()` 淘汰 `warm_l1` 时硬编码 `playhead = 0`

- **代码位置**：`src/yacut/pipeline/clip_session_manager.cpp:290-298`
- **实证分析**：`evict_one_locked(std::chrono::nanoseconds{0}, ...)` 以 `|boundary - 0|` 计算距离，导致倒放或时间线中后段播放时，越临近播放头的预热片段反而因距 `0` 最远而被优先踢掉。

---

#### [ ] `EB-08`：`SessionPacketSource::seek()/flush()/reposition()` 无条件清除 `abort`

- **代码位置**：`src/yacut/editor/clip_decode_session.cpp:136-173`、`1080-1087`
- **实证分析**：并发 `abort_in_flight()` 或 `close()` 设置的打断标志会被上述方法中的 `reader_.set_abort(false)` 覆写清除，使 `close()` 或取消期间仍可能阻塞在 `av_seek_frame()` 上。

---

#### [ ] `EB-09`：瞬态软解降级永久污染 `SourceProbeCache`，且首次惰性 `configure()` 失败不回退软解

- **代码位置**：`src/yacut/editor/clip_decode_session.cpp:881-885`、`741-745`
- **实证分析**：
  1. L882–885 将降级后的空 `decoder_backend_` 写回共享 `probe_cache_`，导致一次切后台/设备重置后该路径在后续所有会话中永久丧失硬解能力。
  2. L741–745 仅捕获 `session_invalidated`；若首次惰性 `configure()` 因 `hardware_unavailable` / `backend_creation_failed` 失败，直接报错而不尝试回退软解。

---

#### [ ] `EB-10`：`probe_first_frame()` 无法响应 `closing_`/`abort`、单次 EOS drain 且未重试 `not_ready`

- **代码位置**：`src/yacut/editor/clip_decode_session.cpp:376-401`
- **实证分析**：使用局部 `reader` 最多读取 1024 包，全程不检查 `closing_` 且无法被 `abort_in_flight()` 打断；`submit_packet()` 返回 `not_ready` 直接 `break` 放弃该后端；`container_eof` 后只 `retrieve()` 1 次。

---

#### [ ] `EB-11`：`OpContext` 按 `ClipId` 缓存的 `SerialExecutor` 映射永不回收

- **代码位置**：`src/yacut/editor/ops/op_context.cpp:162-179`
- **实证分析**：`clip_decode_execs_` 与 `clip_io_execs_` 只增不减，长编辑会话持续增删片段时内存单调增长。

---

## 五、第三轮深度穿透复核（审计 C：`CB-01`–`CB-04` 新增缺陷 & 原方案高危陷阱纠偏）

> **复核重点**：在核验前两轮全部条目真伪的基础上，进一步向下穿透各平台硬解后端（`D3D11VA` / `Linux VA-API` / `VideoToolbox` / `MediaCodec` / `OHOS`）、`FrameReorderBuffer`、`ThreadPoolExecutor` 与顶层 `YACutEditor` 状态切换，并对原合并修复方案进行死锁与完备性推演。

---

### 5.1 前两轮审计共同遗漏的 4 项源码缺陷（`CB-01`–`CB-04`）

#### [ ] `CB-01`（P0）：D3D11VA 与 Linux VA-API 硬解运行期零拷贝降级同样触发 `platform_buffer` 类型混淆崩溃

- **代码位置**：
  - `src/yacut/ffmpeg/d3d11va_video_decoder.cpp:801-808`（零拷贝失败置 `platform_zero_copy_failed_ = true` 回落 CPU 回读）、`861`（输出 `TextureKind::cpu_buffer`）
  - `src/yacut/ffmpeg/linux_hw_video_decoder.cpp:474-479`（DMA-BUF 导出失败置 `platform_zero_copy_failed_ = true`）、`524`（输出 `TextureKind::cpu_buffer`）
  - `src/yacut/editor/clip_decode_session.cpp:709-746`（`decode()` 从未同步单帧 `texture_kind`）、`892-905`（`fill_meta()`）
- **实证分析**：
  - 即使完全不触发 `session_invalidated`、也不触发 `configure_decoder()` 软解回退，在 `prefer_platform_buffer_ == true` 下，首帧探测（或 `SourceProbeCache` 命中）会将会话静态字段置为 `texture_kind_ = hal::TextureKind::platform_buffer`。
  - 运行期多路并发下，一旦 `D3D11VAVideoDecoder::try_emit_d3d11_zero_copy()` 或 `LinuxHwVideoDecoder::try_emit_vaapi_zero_copy()` 因共享纹理池/句柄耗尽失败，解码器内部静默置 `platform_zero_copy_failed_ = true` 并回落 `av_hwframe_transfer_data`，产出 `DecodedFrame::texture_kind = TextureKind::cpu_buffer` 的紧凑 YUV 字节缓冲。
  - 但 `RealClipDecodeSession::decode()` 从不回读单帧元数据，`fill_meta()` 仍将 `pkt.kind = platform_buffer` 贴在 CPU 像素字节指针上，下游 `VulkanGpuContext::import_texture()`（`vulkan_gpu_context.cpp:776`）将其强转为原生句柄结构体解引用，直接崩溃/UB。
- **逐项实证方法**：
  - 对照 `d3d11va_video_decoder.cpp:801-808` 与 `clip_decode_session.cpp:741, 896`，确认 `decode_observer_->record_frame_meta()` 记录的 `last_meta.texture_kind` 在常规 `decode()` 路径中从未被消费。

---

#### [ ] `CB-02`（P1）：`recover_after_session_invalidated()` 的 `reset_demux()` 未重置 `ClipDemuxer` 本地状态，经 `EpochBarrier` 定位的帧跳过关键帧 seek 导致自愈失败

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:806-821`（`reset_demux()`）
  - `src/yacut/pipeline/clip_demuxer.cpp:49-52`（`positioned_for()`）、`89-91`（`source_eof_` 短路）、`140-147`（`reset()` vs `abort()`）
  - `src/yacut/pipeline/clip_decoder.cpp:501-515`（`prepare_decode_position()` 的 `already_repositioned` 判定）
- **实证分析**：
  - `reset_demux()` 仅调用了 `demux_ptr->abort(/*preserve_cache=*/false)`（只清空底层 `PacketPrefetcher::cache`），**未调用 `demux_ptr->reset()`，也未清除 `ClipDemuxer` 的 `positioned_`、`continued_`、`source_eof_`、`exhausted_` 与 `lookahead_`**。
  - 在真实生产路径（播放/Scrub/导出/抓帧均先经 `EpochBarrier::reset_local_for_epoch(E, T)` 将 `demux_.positioned_` 置为 `true`、`positioned_target_ = T`）下：若短片段或靠近片尾的 GOP 已将包读至容器末尾（此时 `PacketPrefetcher::cache` 已排空，故 `abort(false)` 不会置 `stream_dropped = true`，而 `ClipDemuxer::source_eof_` 已为 `true`），随后 `submit_packet()` 或 `retrieve()` 报 `session_invalidated` 进入恢复；
  - 新安装的 `next_cd`（`have_epoch_ == false`）在 `prepare_decode_position()`（`clip_decoder.cpp:501-505`）中计算：
    `!demux_.stream_dropped() && !demux_.continued_for(E) && demux_.positioned_for(E, T) && !have_epoch_` → **`already_repositioned == true`！**
  - `next_cd` 因此**直接跳过 `demux_.seek(T)`**，紧接着 `demux_.next()` 命中残留的 `source_eof_ == true` 立即返回 `container_eof`（或吐出 `lookahead_` 中残留的 GOP 中途非关键帧），导致硬解重配与第 2 步软解降级双双失败返回 `end_of_stream` / `missing`。
  - *现有单测漏检原因*：`tests/unit/lifecycle_recovery_test.cpp:495-565` 直接裸调 `session.decode()`，未经过 `position_for_epoch()` + `reset_local_for_epoch()`，`demux_.positioned_` 恒为 `false`。
- **逐项实证方法**：
  - 在 `LifecycleDecodeSelfHeal` 单测中补齐 `quiesce -> position_for_epoch -> reset_local_for_epoch -> resume` 标准屏障序列，并在短素材尾帧 `retrieve()` 注入 `session_invalidated` 即可稳定复现自愈失效。

---

#### [ ] `CB-03`（P1）：`configure_decoder()` 实为“空壳 L1 预热”——未调用 `decoder->configure()`，导致 `warm_l1` 预热失效且掩盖硬解超限回退

- **代码位置**：
  - `src/yacut/editor/clip_decode_session.cpp:594-600`（`configure_decoder()`）
  - `src/yacut/editor/clip_decode_session.cpp:245-269`（`SessionObservingDecoder::skip_first_configure_`）
  - `src/yacut/pipeline/clip_session_manager.hpp:11`（`warm_l1` 契约注释）
  - `src/yacut/platform/android/mediacodec_video_decoder.hpp:13`、`src/yacut/platform/ohos/ohos_video_decoder.hpp:12`
- **实证分析**：
  1. `VideoToolbox`、`MediaCodec`、`Ohos`、`D3D11VA` 与 `FFmpegSoftVideoDecoder` 的构造函数均只分配空 `Impl` 结构体，真正的重开销初始化（`VTDecompressionSessionCreate`、`AMediaCodec_configure/start`、`OH_VideoDecoder_Configure/Start`、`avcodec_open2` 线程池创建，耗时 15～80ms）全部位于 `IVideoDecoder::configure()`。
  2. 尽管 `SessionObservingDecoder` 专门设计了 `skip_first_configure` 标志，`configure_decoder()` 却只调用了 `create_video_decoder()` 而**未调用 `decoder->configure(build_decoder_config())`**，并传入 `already_configured = false`。
  3. 造成两项后果：
     - **后台 `warm_l1` 预热落空**：`prewarm_pool` 上的 L1 预热完全没有初始化系统解码器，冷启动卡顿仍在片段切点首帧渲染线程（`ClipDecoder::prepare_decode_position()` L520）同步引爆；
     - **硬解实例耗尽无法在预热/打开期无感回退软解（`EB-09` 子项 2 根因）**：例如移动端 `soft_max_decoders = 12` 高于部分 SoC 4～8 路 4K 硬解上限，第 2+ 个会话命中 `SourceProbeCache` 跳过探测后，`create_video_decoder()` 返回非空空壳对象，直到渲染首帧调 `configure()` 才报 `backend_creation_failed` / `decode_failed` 直接导致播放报错中断（违背了 `mediacodec_video_decoder.hpp:13` 与 `ohos_video_decoder.hpp:12` 的回退契约）。
- **逐项实证方法**：
  - 检查 `clip_decode_session.cpp:594-600` 与各平台 `VideoDecoder` 构造函数，核实 `configure_decoder()` 返回后底层系统解码器句柄是否仍为 `nullptr`；同时注意无带外参数集的裸 Annex-B 流在 `strict_parameter_sets == false`（默认）下提前调 `configure()` 同样兼容（与 `probe_first_frame()` L365 行为一致）。

---

#### [ ] `CB-04`（P2）：同源硬切过户 `on_handoff_to_clip()` 串用旧 `ClipId` 的 `SerialExecutor` + 复合片段预热缺失过站回收区间

- **代码位置**：
  - `src/yacut/editor/ops/op_context.cpp:153-179`、`src/yacut/pipeline/clip_session_manager.cpp:276-288`、`src/yacut/editor/render_node_evaluator.cpp:108-110`
  - `src/yacut/editor/render_node_evaluator.cpp:323-325` vs `src/yacut/pipeline/clip_session_manager.cpp:467-474`
- **实证分析**：
  1. **同源过户串用 Strand**：`OpContext` 为 `clip_1` 创建 `RealClipDecodeSession` 时绑定了 `clip_io_exec(1)` 与 `clip_decode_exec(1)` 的持久引用；当该会话从 `cooldown` 零重开过户给同源 `clip_2` 后，`RenderNodeEvaluator::executor_for()` 将 `clip_2` 调度在 `clip_decode_exec(2)`，而会话内 `ClipDecoder` 却切回 `clip_decode_exec(1)` 执行（每帧多一次跨 strand 投递；若 `clip_1` 随后重新创建新会话，两个不同片段的活跃会话将争用同一对 `io_exec(1)/decode_exec(1)`，破坏按会话隔离契约）。若改为由 `RealClipDecodeSession` 按值内嵌专属 `SerialExecutor io_exec_{pool}, decode_exec_{pool}`（`SerialExecutorState` 由 `shared_ptr` 保活，销毁安全），可一举消除过户串 strand 与 **`EB-11`（`OpContext` executor map 无限增长）**。
  2. **复合片段/转场附加预热漏填区间**：`append_spec_dry_run_targets()`（`render_node_evaluator.cpp:323-325`）构造 `ClipPrewarmTarget` 时未赋值 `clip_start / clip_end`（均为 0），导致 `sync_window()` L470 `has_bounds = e.clip_end > e.clip_start` 恒为 `false`，追帧跳过后无法按过站 warm 会话自动回收。

---

### 5.2 对原合并修复方案的 3 项高危设计纠偏（避免引入新死锁与漏修）

1. **【严禁采纳】原方案在 `close()` 中“只要 `demux_ != nullptr` 无条件执行 `sync_wait(yield_executor(io_exec_))`”会引发 `runtime.pool` 线程池饥饿死锁**
   - 前一版纠偏只注意到不能在 `close()` 中等 `decode_exec_`，误以为等 `io_exec_` 安全。
   - **死锁实证**：`OpContext` 中 `clip_decode_exec` 与 `clip_io_exec` **共享同一个 `runtime.pool`**，而 `ThreadPoolExecutor::default_thread_count()`（`thread_pool_executor.cpp:15-21`）为 `max(1, hardware_concurrency - 1)`——在 1～2 核环境（或 `MediaGrabber` `worker_threads = 1`，或 `K` 核机器多轨 `when_all_on` 并发 `K-1` 路 `ClipDecodeOp`）下，`eval_clip_decode` 在 `runtime.pool` 工作线程上同步执行 `acquire_active() -> ev->close() -> sync_wait(yield_executor(io_exec_))` 会占满全部工作线程阻塞等待同池队列里的 `io_exec_` 任务，造成 **100% 线程池饥饿死锁**（事实上现有代码在被驱逐会话恰有 `in_flight > 0` 时已存在该死锁窗口，无条件 `yield` 会将其变为单线程池必现死锁）。
   - **正确解法**：由 `PacketPrefetcher::State` 通过 `shared_ptr` 共同保活 `SessionPacketSource` + `MediaStreamReader`（或将 `clip_io_exec` 迁入独立 `io_pool`），使 `close()` 仅置 `stopped/closed/abort` 即可非阻塞断引用返回，不在 `runtime.pool` 工作线程上 `sync_wait` 同池任务。

2. **【架构纠偏】原方案修补会话级静态 `layout_`/`texture_kind_` 无法解决常规 `decode()` 不同步帧元数据及 `CB-01` 零拷贝中途降级**
   - `RealClipDecodeSession::decode()`（`clip_decode_session.cpp:709-746`）常规路径从未读取 `decode_observer_->snapshot_frame_meta()`。若 `configure_decoder()` 回退软解时仅将会话 `layout_` 重置为默认 `yuv420p`，遇到 10-bit（`yuv420p10le`）、4:2:2（`yuv422p` / `yuv422p10le`）或 WebP 动图（`rgba8`）仍会格式错配，且无法覆盖 `CB-01`（D3D11VA / VA-API 运行期从 `platform_buffer` 降级为 `cpu_buffer`）。
   - **正确解法**：各平台硬解与 `FFmpegSoftVideoDecoder` 产出的 `hal::DecodedFrame`（`video_decoder.hpp:90-106`）**本就逐帧携带精确的 `width / height / pixel_format / texture_kind / color`**。应将上述每帧像素描述随 `ClipDecoder` → `VideoResult`（或会话解码返回包）**按帧直传**至 `DynamicDecodedPacket`，会话仅提供不可变的容器几何与静态 HDR 元数据。

3. **【完备性纠偏】原 `P0-A` / `P1-A` / `P1-B` / `P1-C` / `P1-D` / `P1-E` 的 6 处边界补齐**
   - **`P0-A`**：① `decode()` 必须**先获取会话级异步串行锁，再判 `closing_` 并读取当前 `clip_decoder_`**（禁止拿锁前先缓存旧 `shared_ptr<ClipDecoder>`，否则前序帧 `recover` 换新后排队协程仍会在旧 `ClipDecoder` 上重入驱动同一个 `current_hw_decoder`）；② `ClipDecoder` 内部持裸引用 `ClipDemuxer&` 与裸指针 `const KeyframeIndex*`（`clip_decoder.hpp:65, 205`），`position_for_epoch()` 持 `shared_ptr<ClipDecoder>` 仅可调用 `cursor_snapshot()`，绝不可在 `close()` 销毁 `demux_`/`reader_` 后调用 `decode()`。
   - **`P1-A`**：`SessionPacketSource` 仅加 `closed_` 锁存无法阻止运行期 `abort_in_flight(/*permanent=*/false)` 被 `PacketPrefetcher::seek()/flush()` 抹除（Seek/Scrub 时 `closed_ == false`，而 `packet_prefetch.cpp:348, 397` 切到 `io_executor` 后未检查 `state->aborted` 与 `generation`）。需在 `SessionPacketSource` 同时维护 `aborted_` + `closed_`（仅 `clear_abort/adopt_epoch/reposition` 在 `!closed_` 时清 `aborted_`），并在 `PacketPrefetcher::seek/flush` 切线程后校验 `aborted || generation` 变化。
   - **`P1-B`**：`sync_window()` `warm_l0 → warm_l1` 升级结束时，若 `impl_->generation != start_generation`（说明期间 `clear_idle()` 或换草稿 `retain_and_rebind_sessions()` 因 `opening_clips` 跳过了该旧条目），**必须将其从 `entries` 移除并在锁外 `close()`**；仅在 `generation == start_generation && cancel.cancelled(epoch)` 时保留条目并更新 `state = warm_l1`。
   - **`P1-C`**：① `YACutEditor::load()`（`editor.cpp:695`）在 `target_ == EditorTarget::grabber && grabber_->batch_running()` 时应先拒绝或取消等待批处理排空再编译共享管线；② `ClipSessionManager::acquire_active()` 若将 `in_flight > 0` 的旧异源条目摘出交由最后 `ActiveGuard` 释放关闭，必须在 `impl->mutex` 锁外执行 `close()` 且依赖 `P0-C` 消除同池 `sync_wait`。
   - **`P1-D`**：`MediaStreamReader::ReaderStats` 是按值拷贝的 POD 结构体（`media_stream_reader.hpp:133`），不可直接把成员改为 `std::atomic`（会隐式删除拷贝构造），应在 `MediaStreamReader::Impl` 内独立维护 `std::atomic<std::uint64_t> seek_count_` 并暴露 `reader->seek_count()`。
   - **`P1-E`**：`can_continue_sequentially()` 第 0 层 `buffer_covers` 放宽时：① 必须排除 `scrub_hint.accuracy == SeekAccuracy::keyframe`；② `PacketPrefetcher::continue_epoch()` 在 `state_->stream_dropped || reader->io_interrupted()` 时均不得 `arm()`；③ `ClipDecoder::try_select_cached_frame()`（`clip_decoder.cpp:417`）须补齐与 `decode_loop` L912 一致的 `candidate + 2 * frame_duration < source_ts` 稀疏空洞拦截，防止 `held_` 停在旧帧而中间帧已被 `prune_forward` 裁掉时误回吐旧帧。

---

## 六、三轮审计逐项对比与真伪核验总表

| 议题域 | 审计 A | 审计 B | 审计 C（本轮复核） | 实证结论与最终定级 | 归入修复项 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `clip_decoder_` 并发 `decode`/`recover`/`position_for_epoch` UAF 与失效标志抹除 | `DS-01` (P0)<br>`DS-09c` (P2) | `EB-02` (P0) | 补齐异步锁后取指针与 `ClipDecoder` 裸引用 `demux_` 约束 | **实证成立 → P0** | **P0-A** |
| 硬解→软解回退 / 硬解零拷贝中途回退的类型混淆崩溃与元数据竞争 | `DS-02` (P0)<br>`DS-04` (P1) | `EB-01` (P0) | 新增 **`CB-01` (P0)**（D3D11VA/VA-API 零拷贝降级）；纠偏改为**逐帧透传 `DecodedFrame` 元数据** | **实证成立 → P0** | **P0-B** |
| `close()` 期间 `PacketPrefetcher::seek/flush` UAF、`arm()` 断言竞态与同池排空死锁 | `DS-07b` (P1) | `EB-03` (P0) | 纠偏 `arm()` 为 Debug 断言崩溃；揭露 `close()` 在 `runtime.pool` 上 `sync_wait(io_exec_)` 的**饥饿死锁** | **实证成立 → P0** | **P0-C** |
| L1 硬解失效自愈 `reset_demux()` 未重置 `ClipDemuxer` 导致跳过关键帧 seek 自愈失败 | — | — | 新增 **`CB-02` (P1)** | **实证成立 → P1** | **P1-A** |
| `configure_decoder()` 未调 `decoder->configure()` 致 `warm_l1` 空壳预热与硬解超限不回退 | — | `EB-09b` (P2) | 新增 **`CB-03` (P1)**（定位出 `already_configured=false` 空壳预热根因） | **实证成立 → P1** | **P1-B** |
| `SessionPacketSource` 与 `PacketPrefetcher::seek/flush` 覆写清零 `close()` / 运行期 `abort` | `DS-07a` (P1) | `EB-08` (P2) | 纠偏单靠 `closed_` 漏修运行期 `abort_in_flight(false)` | **实证成立 → P1** | **P1-C** |
| `sync_window()` `warm_l0→warm_l1` 升级被取消/切代时预算失管与跨草稿残留 | — | `EB-04` (P1) | 补齐 `generation != start_generation` 擦除关闭 vs `cancelled` 更新 `warm_l1` 双分支 | **实证成立 → P1** | **P1-D** |
| `acquire_active()` 在 `in_flight > 0` 时换源串画 + Grabber 异步批处理期 `editor.load()` | — | `EB-05` (P1) | 定位顶层 `editor.cpp:695` 真实触发口与 `ActiveGuard` 锁外关闭红线 | **实证成立 → P1** | **P1-E** |
| `ReaderStats::seek_count` 跨线程 Data Race & `do_scrub_step` 预热早于 `sync_epoch` | — | `EB-06` (P1) | 修正 `do_scrub_step` 函数名、阐明跳 seek 后果及 `ReaderStats` POD 约束 | **实证成立 → P1** | **P1-F** |
| `can_continue_sequentially()` 第 0 层缓冲命中条件过严及 `held_` 稀疏空洞边界 | `DS-06` (P1) | — | 补齐 `keyframe` 模式排除、`io_interrupted` 与 `try_select_cached_frame` 空洞校验 | **实证成立 → P1/P2** | **P2-A** |
| `SourceProbeCache` 瞬态降级污染全局缓存、缺 `prefer_platform_buffer` 与 `size/mtime` | `DS-05` (P1) | `EB-09a` (P2) | 核实单 `OpContext` 内 `prefer_hw_zero_copy` 恒定，维持防御性加固 | **实证成立 → P2** | **P2-B** |
| 同源过户串用旧 `ClipId` `SerialExecutor`、`OpContext` map 永不回收、复合预热缺区间、`acquire_active` `playhead=0` | — | `EB-07` (P2)<br>`EB-11` (P2) | 新增 **`CB-04` (P2)**（会话内嵌 `SerialExecutor` 可一并根治过户串 strand 与 `EB-11`） | **实证成立 → P2** | **P2-C** |
| `video_keyframes()` 返回裸指针、`open_container`/`probe_first_frame` 取消与 drain、头时长偏短尾部短路 | `DS-03` (P0)<br>`DS-08a` (P2)<br>`DS-09a/b` (P2) | `EB-10` (P2) | 全量核查 6 处 `video_keyframes()` 调用点当前均受锁/`ActiveGuard` 保护 | **实证成立 → P2** | **P2-D** |
| 尾部越界短路导致 `clip_decode_op.cpp:80` 的 `EdgeOverflowPolicy::loop` 二次夹取失效 | `DS-08b` (P2) | — | 复核确认 `normalize_overflow_source_ts()` 欧氏取模已保证 `< duration_` | **实证证伪（不成立）** | 无需修复 |

---

## 七、修正后的最终修复方案与逐项实证决策清单

> 以下清单已剔除会导致死锁或漏修的旧方案，每一项均附带**源码实证核验点**，便于逐条实证后决策落地。

### 第一批：P0（崩溃 / UAF / 线程池死锁 — 优先实证与决策）

- [ ] **P0-A（`DS-01` + `EB-02` + `DS-09c`）— 会话级解码互斥、`ClipDecoder` 生命周期与局部失效判定**
  - **实证核验点**：核查 `media_grabber.cpp:44, 950`（4 槽并发）及 `YACutPlayer` 多 Token 并发进入同一 `RealClipDecodeSession::decode()` 时，`clip_decode_session.cpp:710-745`、`793-800`、`1033` 对 `clip_decoder_` 和 `decode_observer_->session_invalidated` 的并发访问。
  - **修正方案**：
    1. `clip_decoder_` 改为 `std::shared_ptr<pipeline::ClipDecoder>`；`position_for_epoch()` 持 `shared_ptr` 快照调用 `cursor_snapshot()`；
    2. `RealClipDecodeSession` 引入会话级异步串行锁，包裹整个 `decode()`（含 `recover_after_session_invalidated()`）：**必须在拿到异步锁之后**再检查 `closing_` 并读取当前 `clip_decoder_`，单次调用局部读取/清零失效状态；
    3. `recover` 第 1 步先卸下旧 `ClipDecoder` 并完整重置 `ClipDemuxer`，再重配 `current_hw_decoder->configure()`。

- [ ] **P0-B（`DS-02` + `DS-04` + `EB-01` + `CB-01`）— 逐帧透传 `DecodedFrame` 元数据，根除类型混淆与元数据竞争**
  - **实证核验点**：核查 `clip_decode_session.cpp:594-600`（硬解创建失败回退）、`863-880`（`recover` 软解回退遇到 `cancelled`）、`d3d11va_video_decoder.cpp:801-808` 与 `linux_hw_video_decoder.cpp:474-479`（硬解零拷贝运行期回落 `cpu_buffer`）四条路径下 `fill_meta()` 输出的 `pkt.kind` / `pkt.layout` 与 `pkt.raw_frame` 真实载荷是否失配。
  - **修正方案**：
    1. 让 `ClipDecoder` / `VideoResult`（或会话解码返回结构）保留并透传 `hal::DecodedFrame` 自带的每帧 `width`、`height`、`pixel_format`、`texture_kind`、`color`；
    2. `DynamicDecodedPacket` 优先采用帧自带像素描述，会话仅填充不可变的容器几何（SAR/旋转）与 `hdr_metadata_`（会话级 `decoded_width_`/`layout_`/`texture_kind_`/`source_color_` 仅作构造期查询与未填帧元数据的旧 mock 兜底，且读写受 `lifecycle_mutex_` 保护）；
    3. `active_decoder_backend()` 改为持 `lifecycle_mutex_` 按值返回 `std::string`。

- [ ] **P0-C（`EB-03` + 线程池饥饿死锁纠偏）— 非阻塞安全拆除 `PacketPrefetcher` 与底层包源**
  - **实证核验点**：① 核查 `packet_prefetch.cpp:346-353, 395-402` `seek/flush` 期间 `in_flight() == 0` 导致 `close()` 提前析构 `packets_/reader_`；② 核查 `thread_pool_executor.cpp:15-21` 在 1～2 核环境（`pool` 仅 1 线程）下 `eval_clip_decode -> acquire_active -> ev->close() -> sync_wait(yield_executor(io_exec_))` 的同池等待死锁。
  - **修正方案**：
    1. 将 `MediaStreamReader` 与 `SessionPacketSource` 的所有权升级为 `std::shared_ptr` 并由 `PacketPrefetcher::State` 共同持有（或在 `State` 最后在途 `read_once`/`seek`/`flush` 退出时释放 `source`），同时在 `seek()`/`flush()` 发现 `state->stopped` 时直接退出不再投递 `*state->consumer_executor`；
    2. `RealClipDecodeSession::close()` 置 `closing_ = true`、`packets_->close_source()`、`demux_->shutdown()` 后即可等待 `active_epoch_ops_ == 0` 并释放会话侧指针，**无需在 `runtime.pool` 线程上执行 `sync_wait(yield_executor(io_exec_))`**（可选进一步将 `clip_io_exec` 迁至独立 `io_pool` 彻底隔离阻塞磁盘 IO 与解码计算）；
    3. **红线约束**：严禁在 `close()` 中 `sync_wait` 任何运行在 `decode_exec_` 或同 `runtime.pool` 上的任务。

---

### 第二批：P1（自愈正确性 / 真 L1 预热 / 会话池与取消契约）

- [ ] **P1-A（`CB-02`）— 修复 `recover_after_session_invalidated()` 漏重置 `ClipDemuxer` 导致跳过关键帧 seek**
  - **实证核验点**：核查 `clip_decode_session.cpp:806-821` `reset_demux()` 后 `ClipDemuxer::positioned_` 与 `source_eof_` 未清零，导致 `clip_decoder.cpp:501-507` 误判 `already_repositioned == true`。
  - **修正方案**：为 `ClipDemuxer` 提供完整恢复重置接口（清空 `lookahead_`、`source_eof_`、`exhausted_`、`out_of_range_tail_`，并将 `positioned_ = false; continued_ = false;`），在 `reset_demux()` 中调用，确保新 `ClipDecoder` 必然重新 `seek` 到目标前关键帧。

- [ ] **P1-B（`CB-03` + `EB-09b`）— 落实真 `warm_l1` 解码器预配置与硬解超限即场回退软解**
  - **实证核验点**：核查 `clip_decode_session.cpp:594-600` 未调用 `decoder->configure(build_decoder_config())` 且传 `already_configured = false`。
  - **修正方案**：在 `configure_decoder()` 中对创建的硬解器立即执行 `decoder->configure(build_decoder_config())`（传入 `make_clip_decoder(..., /*already_configured=*/true)`）；若硬解创建为空或 `configure()` 失败，当场回退构造并 `configure()` `FFmpegSoftVideoDecoder`、清空当前会话 `decoder_backend_`（不覆写全局 `SourceProbeCache`）；对于裸 Annex-B 流延迟到首包 `submit_packet()` 才报硬解初始化失败的极端情况，在首次解码尚未产出帧时同样允许回退软解重试一次。

- [ ] **P1-C（`DS-07a` + `EB-08`）— 修复 `SessionPacketSource` 与 `PacketPrefetcher` 抹除 `abort` 标志**
  - **实证核验点**：核查 `clip_decode_session.cpp:136-169` 无条件 `reader_.set_abort(false)` 以及 `packet_prefetch.cpp:348, 397` 切线程后未校验 `state->aborted`。
  - **修正方案**：`SessionPacketSource` 维护 `aborted_` 与不可逆 `closed_` 双标志：`abort_in_flight()` 置 `aborted_ = true; reader_.set_abort(true)`，`close_source()` 置 `closed_ = true; aborted_ = true; reader_.set_abort(true)`；`next/seek/flush` 在 `closed_ || aborted_ || context.epoch < epoch_` 时直接返回 `cancelled` 且绝不清 `abort`；仅 `clear_abort/adopt_epoch/reposition` 在 `!closed_` 时清除 `aborted_`。同步在 `PacketPrefetcher::seek/flush` 切至 `io_executor` 后校验 `state->stopped || state->aborted || generation` 变化。

- [ ] **P1-D（`EB-04`）— 修复 `ClipSessionManager::sync_window()` `warm_l0 → warm_l1` 取消/切代分支泄漏**
  - **实证核验点**：核查 `clip_session_manager.cpp:627-632` 在 `!need_new_session` 时既不关闭也不更新状态。
  - **修正方案**：在 L627 分支中，若 `impl_->generation != start_generation`（期间发生了 `clear_idle` 或草稿替换），从 `impl_->entries` 中擦除该 `target.clip_id` 并移入 `discard_to_close` 在锁外 `close()`；若 `generation == start_generation`（仅 `cancel.cancelled(epoch)`），且 `achieved == warm_l1`，将条目更新为 `warm_l1` 纳入预算与淘汰治理。

- [ ] **P1-E（`EB-05`）— 杜绝 `in_flight > 0` 换源串画与 Grabber 批处理运行期重编译**
  - **实证核验点**：核查 `clip_session_manager.cpp:227` 与 `editor.cpp:695-702`。
  - **修正方案**：① `YACutEditor::load()` 在 `target_ == EditorTarget::grabber && grabber_->batch_running()` 时先取消并等待批处理排空（或返回忙错误）；② `ClipSessionManager::acquire_active()` 若遇 `entry.asset_id != asset_id && entry.in_flight > 0`，将旧 `Entry` 从主表摘出转为孤儿退役会话（由最后一个 `ActiveGuard::release()` 在 `impl->mutex` 锁外关闭），并为新 `asset_id` 独立创建新会话。

- [ ] **P1-F（`EB-06`）— 消除 `seek_count` Data Race 并调整 `do_scrub_step()` 预热时序**
  - **实证核验点**：核查 `media_stream_reader.hpp:139` / `clip_decode_session.cpp:1115` 与 `player_scrub.cpp:104-109`。
  - **修正方案**：① 保持 `ReaderStats` POD 可拷贝性，在 `MediaStreamReader::Impl` 中新增独立 `std::atomic<std::uint64_t> seek_count_` 并暴露 `MediaStreamReader::seek_count() const noexcept` 供 `reader_seeks()` 调用；② `player_scrub.cpp` `do_scrub_step()` 将 `dispatch_prewarm()` 移至 `sync_epoch()` 成功之后。

---

### 第三批：P2（Scrub 缓存命中优化 / 架构整洁度 / 边界加固）

- [ ] **P2-A（`DS-06` + `held_` 空洞加固）**：`can_continue_sequentially()` 第 0 层在 `scrub_hint.accuracy != SeekAccuracy::keyframe` 时允许 `buffer_covers` 免物理 seek 命中，同时保证 `PacketPrefetcher::continue_epoch()` 在 `stream_dropped || io_interrupted` 时不调 `arm()`，并在 `ClipDecoder::try_select_cached_frame()` 补齐 `candidate + 2 * frame_duration < source_ts` 空洞保护。
- [ ] **P2-B（`DS-05` + `EB-09a`）**：移除 `recover_after_session_invalidated()` 软解降级对全局 `SourceProbeCache` 的覆写；缓存 Key 扩展为 `(path, prefer_platform_buffer, file_size, mtime)`。
- [ ] **P2-C（`CB-04` + `EB-07` + `EB-11`）**：由 `RealClipDecodeSession` 按值内嵌专属 `SerialExecutor`（同时消除同源过户串 strand 与 `OpContext` executor map 无限增长）；`append_spec_dry_run_targets()` 补齐 `clip_start / clip_end`；`acquire_active()` 驱逐传入当前 `token.timeline_ts` 作为 `playhead`。
- [ ] **P2-D（`DS-03` + `DS-08a` + `DS-09a/b` + `EB-10`）**：`video_keyframes()` 改为值查询或 `shared_ptr<const KeyframeIndex>`；`open_container()` 入口持锁判 `closing_`；`probe_first_frame()` 响应 `closing_/abort`、支持 `not_ready` 继续喂包与循环 EOS drain；修正头时长偏短素材冷态尾部短路。

### 配套测试与验证要求（须在 TSan + ASan/UBSan 下通过）

1. **并发解码 + 故障自愈 + 帧元数据一致性**：4 槽并发 `decode()` + 经 `EpochBarrier` 定位的短素材尾帧注入 `session_invalidated`（覆盖 `CB-02`）+ 软解返回 `cancelled` 后下一帧类型校验（覆盖 `EB-01`）+ 模拟硬解运行期 `platform_buffer → cpu_buffer` 零拷贝降级（覆盖 `CB-01`）；
2. **真 L1 预热与超限回退**：`configure_decoder()` 后验证底层解码器已完成 `configure()`，且模拟第 N 路硬解 `configure()` 失败时当场无感回退软解并正确产出 10-bit / 4:2:2 帧（覆盖 `CB-03`、`DS-04`）；
3. **关闭排空与单线程 `pool` 防死锁压测**：在 1 线程 `ThreadPoolExecutor` 上并发执行 `eval_clip_decode` 驱逐（含在途 `PacketPrefetcher::seek/flush/arm`）与 `close()`（覆盖 `P0-C` 死锁红线与 `EB-03`）；
4. **运行期与关闭期 `abort` 不被抹除单测**：慢速/阻塞 `seek` 期间并发触发 `abort_in_flight(false)` 与 `close()`（覆盖 `P1-C`）；
5. **会话池状态机单测**：`sync_window()` `warm_l0 → warm_l1` 升级期间分别注入 `cancel` 与 `retain_and_rebind_sessions()`（覆盖 `P1-D`），以及 `in_flight > 0` 换源不串画单测（覆盖 `P1-E`）。
