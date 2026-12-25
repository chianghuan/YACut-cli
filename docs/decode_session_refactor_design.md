# DecodeSession 重构架构设计（分层状态机 · 变量归并 · 策略解耦）

> **状态**：重构设计方案（待结合审计实证决策后分步实施）
> **基线**：`master`（`b62dbdd`，2026-12-25）
> **目标**：在不改变外部 `RenderPlan` 与 `ClipSessionManager` 五态会话池大架构的前提下，对 `RealClipDecodeSession`（`src/yacut/editor/clip_decode_session.{hpp,cpp}`）进行结构性重构——通过**正交分层状态机**、**按线程所有权的 5 桶内存归并**、**逐帧自描述元数据传递**与**纯函数优化策略层**，一次性系统根治审计报告中的全部并发竞态、生命周期 UAF、线程池饥饿死锁与类型混淆缺陷，实现“**繁而不杂，多但不乱**”。
> **关联文档**：[decode_session_audit.md](decode_session_audit.md)、[render_plan_architecture.md](render_plan_architecture.md)、[scrub.md](scrub.md)、[lifecycle_and_recovery_design.md](lifecycle_and_recovery_design.md)、[coroutine_executor.md](coroutine_executor.md)

---

## 1. 重构背景与根因诊断

### 1.1 区分“必要复杂度”与“偶然混乱”

当前 `clip_decode_session.cpp`（1,162 行，类内平铺 38 个成员变量）在三轮代码审计（见 [decode_session_audit.md](decode_session_audit.md)）中暴露出 `P0/P1/P2` 共十余项缺陷。首先要明确的是，该模块承载的 **8 项核心能力均属于高价值“必要复杂度”**，不能靠简单删减功能来换取简单性：

1. **Lottie 矢量快路径**：微秒级识别 JSON 矢量动画，跳过整套 FFmpeg 解复用与解码器开销；
2. **同源首帧探测缓存（`SourceProbeCache`）**：省去同源多片段重复创建探测解码器与试解首帧的 50～100ms 延迟；
3. **L0 / L1 两阶段打开与后台预热**：L0 仅开容器不占硬解名额，L1 在切点前后台完成解码器初始化；
4. **同源硬切零重开过户（`on_handoff_to_clip`）**：复用 `cooldown` 热会话，同 GOP 正向硬切免重开、免重解；
5. **前置越界确定性短路**：负时刻与越过尾帧的 Scrub 请求直接返回 `EOS`，保护热重排缓存不被冲空；
6. **Epoch / Scrub 三级免 Seek / 免 Flush 协同**：重排缓冲纯查表、同 GOP 短距前向续解、跨 GOP 硬重定位按代价分级；
7. **GPU 平台缓冲零拷贝与动态回落**：支持 `CVPixelBuffer` / D3D11 共享纹理 / VA-API DMA-BUF 零拷贝直通及运行期自动降级 CPU 回读；
8. **硬件解码会话失效 L1 两级自愈**：切后台或设备重置触发 `session_invalidated` 时，自动执行“1× 原地硬解重建追帧 → FFmpeg 软解保底追帧”。

既然功能本身合理，代码之所以变得脆弱难维护，根源在于以下**三大结构性病灶（偶然混乱）**：

1. **隐式状态碎片化（无显式状态机）**
   旧代码用 `closing_`、`reader_ != nullptr`、`lottie_ != nullptr`、`clip_decoder_ != nullptr`、`!decoder_backend_.empty()`、`continued_epoch_ == epoch` 等十几个分散条件拼凑当前状态。缺乏显式状态机守卫导致大量**非法笛卡尔积状态**在运行期真实出现（例如：`decoder_backend_` 已清空切软解但 `texture_kind_` 仍为 `platform_buffer` [`EB-01`]；`ClipDecoder` 已构造但底层硬解器未 `configure()` [`CB-03`]；`recover` 打断了预读但 `ClipDemuxer::positioned_` 仍为 `true` [`CB-02`]）。
2. **变量所有权混放（38 个字段平铺，一把锁半覆盖）**
   构造期常量、L0 容器只读信息、属于单帧产物的动态像素格式、`io_exec_` 专属对象、`decode_exec_` 专属对象与跨线程控制标志全部平铺在同一 `private:` 块中。部分路径持 `lifecycle_mutex_`，部分路径（如 `decode()`、`fill_meta()`、`recover` 元数据写回）无锁裸读裸写，直接滋生 UAF 与 Data Race（`DS-01`、`DS-02`、`EB-02`）。
3. **优化策略与状态副作用纠缠（Policy 与 Mechanism 混写）**
   8 项条件优化全部以跨函数内联 `if-else` 形式直接修改会话成员变量（如 `can_continue_sequentially` 一边判断一边修改 `scrub_planner_`，`recover` 一边降级一边覆写全局 `probe_cache_`），任何一条分支提前返回或取消都会留下半途脏状态。

### 1.2 重构架构护栏

1. **外部契约零破坏**：保持 `pipeline::IClipDecodeSession`、`ClipSessionManager` 五态协议与 `EpochBarrier` 四阶段调用序兼容；
2. **无异常、零分配热路径**：延续 `Expected / Status / VideoResult` 错误表达，稳态单帧解码不引入额外像素拷贝；
3. **同池零同步阻塞**：严禁在 `EditorRuntime::pool` 工作线程上 `sync_wait` 同池任务，在 1 核/2 核受限环境下亦保证数学无死锁。

---

## 2. 分层状态机设计：全量输入汇总与“1 主 + 2 子”正交迁移

### 2.1 全量输入事件清单（10 外部输入 + 4 内部反馈）

将进入 `RealClipDecodeSession` 的所有调用与底层回调统一建模为 **14 个离散事件**：

| 平面 | 事件代号 | 对应接口 / 触发源 | 调用线程上下文 | 前置语义约束 |
| :--- | :--- | :--- | :--- | :--- |
| **生命周期面** | `E_OpenL0` | `open_container()` | `prewarm_pool` / `decode_exec` / 调用线程 | `ClipSessionManager::opening_clips` 保证同会话单线程调用 |
| **生命周期面** | `E_ConfigL1` | `configure_decoder()` | `prewarm_pool` / `decode_exec` / 调用线程 | 须在 L0 就绪后调用；完成后底层解码器必须已完成真实 `configure()` |
| **生命周期面** | `E_Handoff(cid)` | `on_handoff_to_clip(cid)` | 持有 `ClipSessionManager::mutex` 的线程 | 仅当会话处于 `cooldown` 且 `in_flight == 0` 时触发 |
| **生命周期面** | `E_Close` | `close()` / `~RealClipDecodeSession()` | 任意线程（**含 `decode_exec` 同线程池工作线程**） | 幂等、不可逆、非阻塞摘钩 |
| **屏障控制面** | `E_Quiesce` | `quiesce()` | 控制线程（`EpochBarrier` 阶段 1） | 上游在途解码 Token 已排空 |
| **屏障控制面** | `E_Position(E, req, hint, force)` | `position_for_epoch(...)` | 控制线程（`EpochBarrier` 阶段 2 活跃片段） | 决策本代次走缓存查表、顺序续解或物理 `seek` |
| **屏障控制面** | `E_Deactivate(E)` | `set_inactive_epoch(E)` | 控制线程（`EpochBarrier` 阶段 2 非活跃片段） | 作废旧代次预读缓存 |
| **屏障控制面** | `E_ResetLocal(E, ts)` | `reset_local_for_epoch(E, ts)` | 控制线程（`EpochBarrier` 阶段 3） | 严格依据本代次 `EpochPlan` 复位 `ClipDemuxer`，不触碰 `reader` |
| **屏障控制面** | `E_Resume` | `resume()` | 控制线程（`EpochBarrier` 阶段 4） | 解除非永久打断标志，允许新代次发放 |
| **抢占取消面** | `E_Abort(perm)` | `abort_in_flight(perm)` | 任意线程随时抢占 | 原子打断底层阻塞 IO 与预读挂起协程 |
| **数据解码面** | `E_Decode(op, tok)` | `decode(op, tok, metrics)` | `decode_exec`（支持多槽 Token 并发进入排队） | 输出自描述帧产物或状态码 |
| **内部反馈** | `F_HwConfigFail` | `IVideoDecoder::configure()` 或首包建会话失败 | `ConfiguringL1` 或首帧 `decode_exec` | 硬解资源耗尽或规格不支持，驱动无缝回退软解 |
| **内部反馈** | `F_SessionInvalidated` | 解码器返回 `ErrorCode::session_invalidated` | `decode_exec` | OS 回收硬解会话，驱动 L1 自愈阶梯 |
| **内部反馈** | `F_ZeroCopyDegraded` | 硬解单帧回落 `TextureKind::cpu_buffer` | `decode_exec` | **不触发状态迁移**，直接随该帧值元数据透传下游 |
| **内部反馈** | `F_StreamBroken` | `reader.io_interrupted()` 或 `demux.stream_dropped()` | `io_exec` / `decode_exec` | 约束下一代次禁止免 seek 向前读新包（仍允许纯缓存查表） |

---

### 2.2 “1 主 + 2 子”正交分层状态机拓扑

为避免状态组合爆炸，将状态拆分为 **主生命周期状态机 `LifecycleState`**，以及仅在 `ReadyL1_Video` 态内部存活的两个正交子状态机：**解码后端阶梯 `DecoderTier`** 与 **代次屏障定位事务 `EpochPlan`**。

```mermaid
stateDiagram-v2
    [*] --> Cold
    Cold --> OpeningL0 : E_OpenL0
    OpeningL0 --> Ready_Lottie : Lottie 探测成功
    OpeningL0 --> ReadyL0_Video : 容器+关键帧表+首帧探测成功
    OpeningL0 --> Closed : 打开失败 / 期间收到 E_Close

    Ready_Lottie --> Ready_Lottie : E_ConfigL1(幂等No-op) / E_Decode
    Ready_Lottie --> Closing : E_Close

    ReadyL0_Video --> ConfiguringL1 : E_ConfigL1
    ReadyL0_Video --> Closing : E_Close
    ConfiguringL1 --> ReadyL1_Video : 硬解或回退软解 configure() 成功
    ConfiguringL1 --> ReadyL0_Video : 非关闭类配置失败(保留L0容器)
    ConfiguringL1 --> Closing : 期间收到 E_Close

    state ReadyL1_Video {
        state "子机 B：解码后端阶梯 (DecoderTier)" as Tier {
            [*] --> HwActive : 首选硬解 configure() 成功
            [*] --> SwFallback : 无可用硬解或 L1 硬解 configure() 失败
            HwActive --> HwRecovering : F_SessionInvalidated
            HwActive --> SwFallback : 首包延迟 F_HwConfigFail
            HwRecovering --> HwActive : 1x 原地重配 + 关键帧追帧成功
            HwRecovering --> SwFallback : 重配或追帧再次失败(单向锁存)
        }
        --
        state "子机 C：代次定位事务 (EpochPlan)" as Plan {
            [*] --> Unpositioned
            Unpositioned --> Inactive : E_Deactivate(E)
            Unpositioned --> CacheOnlyHit : E_Position(E) 缓冲覆盖但流已断
            Unpositioned --> SequentialContinue : E_Position(E) 流连续可续解
            Unpositioned --> Repositioned : E_Position(E) 物理 seek(target) 成功
            Inactive --> Unpositioned : 下一代 E_Quiesce
            CacheOnlyHit --> Unpositioned : E_ResetLocal(仅推进代次,不arm) -> E_Resume -> E_Quiesce
            SequentialContinue --> Unpositioned : E_ResetLocal(保留缓存并arm) -> E_Resume -> E_Quiesce
            Repositioned --> Unpositioned : E_ResetLocal(清缓存从落点arm) -> E_Resume -> E_Quiesce
        }
    }

    ReadyL1_Video --> Closing : E_Close
    Closing --> Closed : 置永久 closed 锁存 + 等控制面短操作归零 + 断引用
```

---

### 2.3 主状态机 A：`LifecycleState` 状态迁移表

> **核心不变量**：生命周期单向不可逆（除 `ConfiguringL1` 临时失败可退回 `ReadyL0_Video` 外无任何回退边）；一旦进入 `Closing/Closed`，所有入口立即短路返回 `cancelled`。

| 当前状态 | 输入事件 | 守卫条件 | 执行动作 | 目标状态 |
| :--- | :--- | :--- | :--- | :--- |
| `Cold` | `E_OpenL0` | `!closing` | 置 `OpeningL0`；锁外探测 Lottie 或打开 `MediaStreamReader` + 查/跑 `SourceProbeCache` + 构造不可变 `MediaStaticInfo` 与 `IoCore` | `Ready_Lottie` / `ReadyL0_Video` / 失败转 `Closed` |
| `Cold` | `E_ConfigL1` / `E_Decode` | — | 拒绝未打开容器的非法顺序调用（返回 `not_ready` / `failed`） | `Cold` |
| `Cold` | `E_Close` | — | 直接标记终态 | `Closed` |
| `OpeningL0` | `E_Close` | — | 置 `Closing` 并通知在途 `probe_first_frame` 提前中止，L0 完成后不发布直接丢弃 | `Closing → Closed` |
| `Ready_Lottie` | `E_ConfigL1` / `E_Quiesce..E_Resume` | — | 幂等空操作返回 `ok` | `Ready_Lottie` |
| `Ready_Lottie` | `E_Decode` | `0 <= ts < dur` | 在 `decode_exec` 上调用 `lottie->render_at(ts)` 并封装帧 | `Ready_Lottie` |
| `ReadyL0_Video` | `E_ConfigL1` | — | 置 `ConfiguringL1`；锁外创建 `ClipDemuxer`、**真实执行 `decoder->configure()`（失败当场降级 `FFmpegSoftVideoDecoder::configure()`）**、构造 `ClipDecoder` | `ReadyL1_Video` |
| `ReadyL0_Video` | `E_Quiesce..E_Resume` | — | 尚未进入 L1，保持 `EpochPlan = Unpositioned`，不误标定位（防 `EB-06b`） | `ReadyL0_Video` |
| `ReadyL1_Video` | `E_ConfigL1` | — | 幂等返回 `ok` | `ReadyL1_Video` |
| `ReadyL1_Video` | `E_Handoff(cid)` | — | 重置 `EpochPlan = Unpositioned`（后续首个 `ClipRequest` 由 `ClipDecoder` 自动识别同源顺接或重定位） | `ReadyL1_Video` |
| `ReadyL1_Video` | `E_Decode` | — | 进入会话 `AsyncMutex` 串行解码（必要时内部驱动 `DecoderTier` 自愈） | `ReadyL1_Video` |
| `任意非 Closed` | `E_Close` | — | 原子锁存 `IoCore::closed = true`（永久置 `abort`），关闭 `PacketPrefetcher`，等待 `active_barrier_ops == 0` 后清空全部 `shared_ptr` 成员 | `Closed` |

---

### 2.4 子状态机 B：`DecoderTier` 后端自愈阶梯迁移表

| 当前子态 | 触发事件 | 精确迁移步骤（全程在 `DecodeStrand::async_mutex` 独占保护下） | 目标子态 |
| :--- | :--- | :--- | :--- |
| *(L1 初始化)* | 硬解创建且 `configure()` 成功 | 安装 `SessionObservingDecoder(hw, skip_first_configure=true)`，记录 `backend = hw_name` | `HwActive` |
| *(L1 初始化)* | 无硬解 / 硬解创建为空 / `configure()` 失败 | 当场创建并 `configure()` `FFmpegSoftVideoDecoder`，记录 `backend = ""`（**不写回 `SourceProbeCache`**） | `SwFallback` |
| `HwActive` | `F_SessionInvalidated` | 进入 `HwRecovering`：**① 先卸下旧 `ClipDecoder`；② 完整重置 `ClipDemuxer`（清 `lookahead/eof/positioned/continued`）并复位 `IoCore` epoch；③ 对 `hw_decoder->configure()` 原地重配并安装新 `ClipDecoder` 从最近关键帧追帧** | 成功 → `HwActive`（`recovery_count++`）<br>重配或追帧失败 → 转下一步 `SwFallback` |
| `HwActive` | 首包延迟 `F_HwConfigFail`（裸 Annex-B 流） | 尚未产出任何帧时首包初始化硬解失败，直接转 `SwFallback` 流程 | `SwFallback` |
| `HwRecovering` | 硬解重试失败 | **① 卸下旧 `ClipDecoder`；② 再次完整重置 `ClipDemuxer`；③ 创建并 `configure()` `FFmpegSoftVideoDecoder`；④ 更新 `backend = ""`（不污染 `SourceProbeCache`），从关键帧追帧** | `SwFallback`（本会话单向锁存） |
| `SwFallback` | `E_Decode` | 持续使用 `FFmpegSoftVideoDecoder` 解码，不再尝试回切硬解 | `SwFallback` |

---

### 2.5 子状态机 C：`EpochPlan` 代次屏障状态机

用显式结构体 `struct EpochPlan { std::uint64_t epoch = 0; EpochAction action = EpochAction::Unpositioned; std::chrono::nanoseconds target{0}; };` 取代旧版的 `continued_epoch_`：

- **`E_Quiesce`** → 置 `{0, Unpositioned, 0}` 并软打断预读（`preserve_cache = true`）；
- **`E_Position(E, ...)`** → 经纯函数 `EpochPositionPlanner` 计算出 `CacheOnlyHit` / `SequentialContinue` / `Repositioned` 之一，写入 `{E, action, req.source_ts}`；
- **`E_Deactivate(E)`** → 写入 `{E, Inactive, 0}` 并调用 `demux->set_epoch(E)`；
- **`E_ResetLocal(E, ts)`** → **先校验 `plan.epoch == E`**：
  - 若 `plan.epoch != E || plan.action == Unpositioned`（例如该会话在 `E_Position` 时还是 `ReadyL0_Video`，在 `E_Position` 与 `E_ResetLocal` 之间刚后台升级成 `ReadyL1_Video`）：**什么都不做**，保持 `demux->positioned_for(E, ts) == false`，交由后续 `ClipDecoder` 自行补做精准 `seek`（从根源封死 `EB-06b`）；
  - 若 `CacheOnlyHit`：仅推进 `demux` 代次以供重排缓存查表，**绝不调用 `PacketPrefetcher::arm()`**（解决 `DS-06`）；
  - 若 `SequentialContinue`：调用 `demux->continue_after_epoch(E, ts)` 保留预读包并续 `arm()`；
  - 若 `Repositioned`：调用 `demux->reset_after_reposition(E, ts)` 清旧缓存并从新物理落点 `arm()`。

---

## 3. 内存变量归类归并与同步铁律

### 3.1 第一步先做“减法”：剥离会话上的 5 个可变像素格式字段

旧代码中 `decoded_width_`、`decoded_height_`、`layout_`、`texture_kind_`、`source_color_` 作为会话可变成员存在，是导致 `DS-02`（元数据跨线程 Data Race）、`DS-04` / `EB-01`（软解回退类型混淆崩溃）和 `CB-01`（硬解零拷贝中途回落 `cpu_buffer` 类型混淆崩溃）的共同病根。

重构后：
- 所有硬解与软解后端产出的 `hal::DecodedFrame` 本就携带该帧真实的 `{width, height, pixel_format, texture_kind, color}`；
- 让这组轻量 POD（`FrameFormatDesc`）随解码结果**按值直传**至 `ClipDecodeOp` / `MediaGrabber`；
- 会话只保留**只读**的容器显示几何（SAR / 旋转 / 翻转）与静态 `hdr_metadata`，由纯函数在出口一次性合成为 `DynamicDecodedPacket`。会话在运行期不再发生任何像素格式写回。

---

### 3.2 五桶物理归并总表（零散落成员）

将剩余全部字段严格按**生命周期可变性 + 线程亲和性**装入 5 个结构体桶：

| 桶编号与名称 | 收纳字段 | 读写生命周期与线程归属 | 同步原语 |
| :--- | :--- | :--- | :--- |
| **Bucket 1**<br>`const SessionConfig cfg_` | `path`、`backends`、`prefer_platform_buffer`、`probe_cache`、`fallback_fps` | 构造期初始化，全生命周期不可变 | **无锁**（`const`） |
| **Bucket 2**<br>`shared_ptr<const MediaStaticInfo> media_` | `duration`、编码宽高、旋转/翻转/SAR、容器帧率、编解码器名、码流格式、`has_alpha`、`container_color`、`hdr_metadata`、`parameter_sets`、`extradata`、**`KeyframeIndex keyframes`（值持有）**、`probe_seed_format`（仅作无帧期查询兜底） | `OpeningL0` 线程局部构建，`OpeningL0 → ReadyL0` 一次性发布后**永久只读** | 发布后持 `shared_ptr<const MediaStaticInfo>` **零锁读取**，与 `reader` 销毁解耦（根除 `DS-03` 裸指针风险） |
| **Bucket 3**<br>`shared_ptr<IoCore> io_` | 值内嵌 `SerialExecutor io_exec`、`MediaStreamReader reader`、`mutex io_mtx`、`atomic<uint64_t> epoch`、`atomic<bool> aborted`、`atomic<bool> closed`、`atomic<uint64_t> seek_count` | **由会话与 `PacketPrefetcher::State` 共享 `shared_ptr` 保活**；`reader` 仅在 `io_mtx` 下访问；控制标志与统计全原子 | `closed` 一旦置 `true` 永久锁存 `aborted = true`（根除 `EB-08`）；**`close()` 零 `sync_wait` 非阻塞断引用**（根除 `EB-03` 与单线程池死锁） |
| **Bucket 4**<br>`DecodeStrand strand_` | 值内嵌 `SerialExecutor decode_exec`、协程锁 `AsyncMutex mutex`、`DecoderTier tier`、`shared_ptr<IVideoDecoder> decoder`、`unique_ptr<ClipDemuxer> demux`、`shared_ptr<ClipDecoder> clip_decoder`、`ScrubPlanner scrub_planner` | `decode()` 与 `RecoveryLadder` 全程在 `strand_.mutex` 协程锁内串行独占；内嵌专属 `SerialExecutor` 随会话生灭 | 协程 `AsyncMutex` 串行化并发 Token（根除 `DS-01`/`EB-02`）；内嵌 strand 一并根除同源过户串 strand（`CB-04`）与 `OpContext` map 泄漏（`EB-11`） |
| **Bucket 5**<br>`ControlBlock ctrl_` | `mutable mutex mtx`、`condition_variable barrier_cv`、`LifecycleState state`、`EpochPlan epoch_plan`、`size_t active_barrier_ops`、`string active_backend`、`shared_ptr<ClipDecoder> cursor_view`、`shared_ptr<LottieAnimationDecoder> lottie` | 跨线程状态跃迁与轻量句柄快照 | **纯叶子锁 `ctrl_.mtx`**（临界区仅允许纳秒级枚举读写与 `shared_ptr` 拷贝） |

---

### 3.3 核心 C++ 数据结构骨架

```cpp
enum class LifecycleState : std::uint8_t {
  cold = 0,
  opening_l0,
  ready_lottie,
  ready_l0_video,
  configuring_l1,
  ready_l1_video,
  closing,
  closed,
};

enum class DecoderTier : std::uint8_t {
  hw_active = 0,
  hw_recovering,
  sw_fallback,
};

enum class EpochAction : std::uint8_t {
  unpositioned = 0,
  inactive,
  cache_only_hit,
  sequential_continue,
  repositioned,
};

struct EpochPlan {
  std::uint64_t epoch = 0;
  EpochAction action = EpochAction::unpositioned;
  std::chrono::nanoseconds target{0};
};

// Bucket 2：L0 打开后永久只读的容器静态事实（含关键帧索引值对象）。
struct MediaStaticInfo {
  std::chrono::nanoseconds duration{0};
  std::uint32_t coded_width = 0;
  std::uint32_t coded_height = 0;
  int rotation_cw = 0;
  bool flip_horizontal = false;
  std::uint32_t sar_num = 1;
  std::uint32_t sar_den = 1;
  core::RationalFps fps{30, 1};
  std::string codec_name;
  std::string pixel_format_name;
  std::uint32_t codec_tag = 0;
  hal::BitstreamFormat bitstream_format = hal::BitstreamFormat::annexb;
  bool has_alpha = false;
  hal::ColorInfo container_color{};
  std::optional<hal::HdrStaticMetadata> hdr_metadata;
  std::vector<std::vector<std::uint8_t>> parameter_sets;
  std::vector<std::uint8_t> extradata;
  core::KeyframeIndex video_keyframes;
  SourceProbeMeta initial_probe;
};

// Bucket 3：由会话与 PacketPrefetcher::State 通过 shared_ptr 共同保活的 IO 内核。
class SessionIoCore final : public pipeline::IEncodedPacketSource {
 public:
  explicit SessionIoCore(core::Executor& base_pool,
                         std::unique_ptr<ffmpeg::MediaStreamReader> reader);

  core::SerialExecutor& io_executor() noexcept { return io_exec_; }
  void abort_in_flight() noexcept;   // aborted_ = true; reader_->set_abort(true)
  void close_permanently() noexcept; // closed_ = true; aborted_ = true; reader_->set_abort(true)
  void resume_if_open() noexcept;    // if (!closed_) { aborted_ = false; reader_->set_abort(false); }
  core::Status adopt_epoch(std::uint64_t epoch) noexcept;
  core::Status reposition(std::uint64_t epoch, std::chrono::nanoseconds target);

  bool io_interrupted() const noexcept;
  std::uint64_t seek_count() const noexcept {
    return seek_count_.load(std::memory_order_relaxed);
  }
  // IEncodedPacketSource::next / seek / flush 内部均校验 closed_ || aborted_ || ctx.epoch < epoch_
 private:
  core::SerialExecutor io_exec_;
  std::mutex io_mtx_;
  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  std::uint64_t epoch_ = 0;
  std::atomic<bool> aborted_{false};
  std::atomic<bool> closed_{false};
  std::atomic<std::uint64_t> seek_count_{0};
};
```

---

### 3.4 三条机械同步与无死锁铁律（Invariants）

1. **叶子锁铁律（Leaf-Lock Invariant）**
   持有 `ControlBlock::mtx` 期间，**严禁**执行任何磁盘 IO、FFmpeg 调用、解码器 `configure/flush`、协程 `sync_wait` 或获取 `SessionIoCore::io_mtx_`。一切重操作均遵循 `锁内校验状态并拷贝局部 shared_ptr → 锁外执行 → 锁内提交新状态（二次校验 state != closing）` 的三段式模板。
2. **严格单向锁序（Strict Lock Hierarchy）**
   系统中涉及本模块的互斥锁固定全序为：
   `ClipSessionManager::Impl::mutex` → `RealClipDecodeSession::ControlBlock::mtx` → `PacketPrefetcher::State::mutex`；
   `SessionIoCore::io_mtx_` 仅在锁外由 `io_exec_` 或控制面 `BarrierOpGuard` 持有，且打断它只通过无锁原子 `aborted_ / closed_`。不存在任何环路等待。
3. **同池零同步等待铁律（Zero Same-Pool `sync_wait`）**
   `close()` 仅等待控制面极短的 `active_barrier_ops == 0`（从不在 `decode_exec_` 上增减），对 `io_exec_` 与 `decode_exec_` 全部采用 **`closed_` 锁存 + `shared_ptr` 引用自然归零析构**，彻底消除在 1～2 核单线程 `runtime.pool` 上 `eval_clip_decode -> acquire_active -> ev->close()` 自锁的可能。

---

## 4. 条件优化策略的收敛管理：做到“繁而不杂，多但不乱”

### 4.1 八大优化策略归位矩阵

| 优化策略 | 重构后归属组件 | 失败/不满足时的安全回退基线 | 与其他组件耦合度 |
| :--- | :--- | :--- | :--- |
| 1. Lottie 矢量快路径 | `LottieEngine`（引擎变体之一） | 非 Lottie 文件在 L0 打开期直接走 `VideoEngine` | 零耦合（`VideoEngine` 无一行 Lottie 判断） |
| 2. 同源探测缓存 | `SourceProbeCache`（多维 Key 纯提示缓存） | 缓存未命中走 `probe_first_frame()`；运行期故障不回写污染缓存 | 仅在 `OpeningL0` 读取/写入一次 |
| 3. L0 / L1 分段预热 | `LifecycleState`（`ReadyL0` vs `ReadyL1`） | `ConfiguringL1` 硬解失败当场回退软解 `configure()` | 由主状态机单向边严格约束 |
| 4. 同源硬切过户 | `E_Handoff` + `ClipDecoder` 同素材顺接 | 跨 GOP 或异方向自动退回 `flush + seek` | 内嵌 `SerialExecutor` 后彻底无跨片段 strand 污染 |
| 5. 前置越界短路 | 纯函数 `check_bounds_short_circuit()` | 处于合法区间或冷态尾帧未知时落入 `ClipDecoder::decode()` | 入口 15 行纯函数，无副作用 |
| 6. Scrub / Epoch 三级免 seek | 纯函数 `EpochPositionPlanner::decide()` | 任一连续性条件不满足自动跌落 `HardReposition` | 纯值输入输出，可脱离 FFmpeg 独立单测 |
| 7. GPU 零拷贝与动态回落 | 硬解后端单帧产出 `DecodedFrame::texture_kind` | 单帧导出失败自动产出 `cpu_buffer`，随帧元数据直传 `ColorNormalizeOp` | 会话层**零代码、零状态**介入 |
| 8. 硬解失效两级自愈 | `VideoEngine::run_recovery_ladder()` | `1× 硬解重配追帧` → 失败单向锁存 `SwFallback 软解追帧` | 封闭在 `strand_.mutex` 单个函数内 |

---

### 4.2 原则一：策略与机制分离（Pure Policy Planner + 安全回退瀑布）

把所有“为了性能走捷径”的多条件判断从状态修改代码中彻底剥离，写成**纯函数卫语句瀑布（Fallback Cascade）**。设计准则是：**每一个优化分支都是保守充分条件；只要有任何一丝不确定，立刻向下跌落到 100% 正确的兜底基线**。

```cpp
// 纯函数：无成员变量修改、无 IO、无锁，1ms 内可在单测穷举全部组合边界。
EpochAction decide_epoch_position(const PositionPolicyInput& in,
                                  pipeline::ScrubPlanner& planner) noexcept {
  // 0. 强制重定位或片段/方向不匹配 → 直接走基线硬 seek
  if (in.force_reposition || !in.cursor.matches(in.request)) {
    planner.reset();
    return EpochAction::repositioned;
  }

  const bool keyframe_scrub =
      in.scrub_hint.active && in.scrub_hint.accuracy == core::SeekAccuracy::keyframe;
  const bool stream_healthy = !in.io_interrupted && in.demux_can_continue;

  // 1. Tier 0：目标已在重排缓冲的稠密覆盖窗口内（已排除 keyframe 模式与 held_ 稀疏空洞）
  if (!keyframe_scrub && in.cursor.densely_covers(in.request.source_ts, in.nominal_frame_dur)) {
    return stream_healthy ? EpochAction::sequential_continue
                          : EpochAction::cache_only_hit;  // 断流仍可纯查表，但不重 arm 预读
  }

  // 2. Tier 1：正放 / 正向 Scrub 同 GOP 有界短距前向追帧
  if (!in.request.reversed && in.cursor.can_continue_forward && !in.cursor.exhausted &&
      stream_healthy && !in.cursor.below_window(in.request.source_ts)) {
    planner.mark_decoded(*in.cursor.last_decoded_pts);
    const pipeline::ScrubPlan plan =
        planner.plan_for(in.scrub_hint, in.request.source_ts, in.keyframes);
    if (plan.mode == pipeline::ScrubSeekMode::sequential && !plan.flush) {
      return EpochAction::sequential_continue;
    }
  }

  // 3. Tier 2（安全兜底基线）：其余全部走物理 seek + 重置预读
  planner.reset();
  return EpochAction::repositioned;
}
```

而在机制执行侧，`position_for_epoch()` 退化为极其直白的平面分发，不再有任何交错条件：

```cpp
switch (action) {
  case EpochAction::cache_only_hit:
  case EpochAction::sequential_continue:
    commit_epoch_plan(epoch, action, request.source_ts);
    return io->adopt_epoch(epoch);
  case EpochAction::repositioned:
    commit_epoch_plan(epoch, EpochAction::unpositioned, {});
    io->abort_in_flight();
    demux->set_epoch(epoch);
    if (const core::Status st = io->reposition(epoch, request.source_ts); !st.ok()) {
      return st;
    }
    commit_epoch_plan(epoch, EpochAction::repositioned, request.source_ts);
    return {};
  default:
    return {};
}
```

---

### 4.3 原则二：引擎变体分派（`std::variant` 隔离异构媒体源）

将 `LottieEngine` 与 `VideoEngine` 作为内部互斥变体持有，顶层 `RealClipDecodeSession` 仅做生命周期守卫与一行 `std::visit` 转发：
- 消除 `open_container`、`configure_decoder`、`decode`、`close` 中散落的 `if (lottie_ != nullptr)`；
- `VideoEngine` 的不变量大幅简化：只要 `VideoEngine` 存在，`media_` 与 `io_` 必然非空；只要处于 `ReadyL1_Video`，`demux_` 与 `clip_decoder_` 必然非空且已完成首次 `configure()`。

---

### 4.4 原则三：单一出口自描述帧装配（Single Exit Assembler）

所有解码帧在交付下游 `ColorNormalizeOp` 或 `MediaGrabber` 前，统一经过唯一的纯函数出口 `assemble_dynamic_packet(DecodedFramePacket&& frame, const MediaStaticInfo& media, DynamicDecodedPacket& out)`：
- 像素载荷属性（`kind`、`layout`、`width`、`height`、`color`）**100% 取自 `frame` 本身**（仅在旧单元测试 Mock 解码器未填宽高时回退 `media.initial_probe`）；
- 容器静态属性（`hdr_metadata`、`rotation_cw`、`flip_horizontal`、`sar_scale_x/y`）**100% 取自不可变的 `media`**；
- 在出口集中放置 Debug 契约断言（`assert(out.raw_frame.valid() && out.width > 0 && out.layout != PixelFormat::unknown)`），任何后端违约在第一现场立即暴露。

---

## 5. 物理模块拆分与渐进实施路线

### 5.1 物理文件拆分结构（由 1,162 行单文件拆为 4 个内聚单元）

```text
src/yacut/editor/
├── source_probe_cache.hpp / .cpp     (~160 行) 多维 Key (path, prefer_platform_buf, size, mtime) 缓存 + 可打断/循环 drain 首帧探测
├── session_io_core.hpp / .cpp        (~170 行) SessionIoCore (shared_ptr 共管 Reader + aborted/closed 原子锁存 + 原子 seek_count)
├── session_planners.hpp / .cpp       (~150 行) EpochPositionPlanner + BoundsShortCircuit 纯函数策略集
└── clip_decode_session.hpp / .cpp    (~360 行) LifecycleState 状态机守卫 + LottieEngine / VideoEngine + AsyncMutex & RecoveryLadder
```

### 5.2 对审计报告全部问题的消解对照表

| 审计修复项（见 `decode_session_audit.md` 第七节） | 在本重构架构中的自然消解机制 |
| :--- | :--- |
| **P0-A**（`DS-01` + `EB-02` + `DS-09c`：`clip_decoder_` 并发 UAF 与失效抹除） | Bucket 4 `DecodeStrand::mutex`（协程 `AsyncMutex`）串行包裹解码与恢复；单次栈上局部捕获失效码；`ControlBlock::cursor_view` 以 `shared_ptr<ClipDecoder>` 提供只读游标快照 |
| **P0-B**（`DS-02` + `DS-04` + `EB-01` + `CB-01`：软解/零拷贝回退类型混淆与元数据竞争） | 删除会话可变像素格式字段，改为 `DecodedFrame` 逐帧按值直传 + `Single Exit Assembler` |
| **P0-C**（`EB-03` + 单线程 `pool` 排空死锁） | Bucket 3 `SessionIoCore` 由会话与 `PacketPrefetcher::State` 共享 `shared_ptr` 保活，`close()` 零 `sync_wait` 非阻塞摘钩 |
| **P1-A**（`CB-02`：`recover` 漏重置 `ClipDemuxer` 跳过关键帧 seek） | `RecoveryLadder` 固定前置动作：卸载旧 `ClipDecoder` + `demux->reset_for_recovery()`（清 `positioned/continued/eof/lookahead`） |
| **P1-B**（`CB-03` + `EB-09b`：`warm_l1` 空壳预热与硬解超限不回退） | `ConfiguringL1 → ReadyL1_Video` 准入契约强制执行 `decoder->configure()`，失败当场降级软解并置 `DecoderTier::sw_fallback` |
| **P1-C**（`DS-07a` + `EB-08`：无条件清 `abort`） | `SessionIoCore` 原子维护 `aborted_` + 不可逆 `closed_` 双锁存，配合 `PacketPrefetcher::seek/flush` 切线程后二次校验 |
| **P1-D / P1-E / P1-F**（`EB-04` / `EB-05` / `EB-06`） | `SessionIoCore::seek_count()` 原子化；`EpochPlan::Unpositioned` 免疫跨屏障升级误标；配合 `ClipSessionManager` 与 `player_scrub` 边界收口 |
| **P2-A / P2-B / P2-C / P2-D**（`DS-03/05/06/08/09`、`EB-07/10/11`、`CB-04`） | `MediaStaticInfo` 值持有 `KeyframeIndex`；`EpochAction::cache_only_hit` + `densely_covers`；`SessionIoCore/DecodeStrand` 内嵌 `SerialExecutor` 消除过户串 strand 与 `OpContext` map 泄漏 |

### 5.3 四步低风险渐进落地建议

为便于逐批验证、随时回滚，实施时无需一次性大爆炸改写，可按以下 4 个独立可提交（Commit）步骤推进：

1. **Step 1（纯函数与数据通路先行）**：打通 `ClipDecoder → VideoResult` 的每帧 `FrameFormatDesc` 值透传，落地 `session_planners.{hpp,cpp}` 纯函数单测与 `source_probe_cache.{hpp,cpp}`（直接闭环 `P0-B`、`P2-A`、`P2-B`、`P2-D`）；
2. **Step 2（IO 内核共享保活与取消锁存）**：抽离 `SessionIoCore` 并让 `PacketPrefetcher::State` 共享持有，去掉 `close()` 对 `io_exec_` 的同池 `sync_wait`，补齐 `seek_count` 原子化（直接闭环 `P0-C`、`P1-C`、`EB-06a`）；
3. **Step 3（分层状态机、真 L1 预配与自愈阶梯收口）**：在 `clip_decode_session.{hpp,cpp}` 落地 `LifecycleState` + `DecoderTier` + `EpochPlan` + `DecodeStrand::AsyncMutex` + 内嵌 `SerialExecutor`（直接闭环 `P0-A`、`P1-A`、`P1-B`、`CB-04`、`EB-11`）；
4. **Step 4（外围会话池与播控收尾 + TSan/ASan 全量压测）**：同步收口 `ClipSessionManager`（`P1-D`、`P1-E`、`EB-07`）、`player_scrub.cpp`（`EB-06b`）与 `editor.cpp` Grabber 忙态校验，补齐单线程池驱逐与屏障故障注入压测。
