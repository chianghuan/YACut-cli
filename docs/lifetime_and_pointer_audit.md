# YACut.CLI 裸指针 / 裸引用与异步生命周期审计报告

- **审计日期**：2026-12-14
- **审计基线**：`master @ d93a655`（`ISSUE-21` 落地之后）
- **审计范围**：`src/yacut/{core,hal,ffmpeg,pipeline,editor,platform}`
- **线程契约准绳（2026-12-15 确认）**：
  1. **对外控制面（`YACutEditor` / `YACutPlayer` / `YACutExporter` / `YACutGrabber`）采用 Thread-Compatible（外部串行同步）契约**：不支持多线程并发调用（并发属调用方 UB，不作修复）；允许经外部同步屏障或互斥锁在不同线程间串行调用或移交所有权（注意回调内不得反抢外部锁）。
  2. **不假设宿主线程 == UI 线程**：内部必须严防 **UI 线程（Win32 WndProc / macOS AppKit 主线程）↔ 宿主线程 / 内部工作与收尸线程** 以及 **引擎内部线程 ↔ 宿主线程** 之间的 data race / race condition。
- **目标**：系统梳理代码库中的裸指针（`T*`、`void*`）、裸引用成员（`T&`）及协程/线程/回调中的 `this` 捕获，区分**真实并发/UAF 隐患**与**刻意保留的非拥有引用**，并逐项评估是否适合用 `std::shared_ptr` / `std::weak_ptr` 优化，明确架构禁区。

---

## 一、总览矩阵

| 编号 | 风险等级 | 模块 | 核心问题 | 是否建议 `shared_ptr` |
| :--- | :--- | :--- | :--- | :--- |
| `L-01` | ✅ 已关闭（外部串行同步契约） | `editor/player` | `YACutPlayer::impl_` 跨线程无锁读写（确认控制面为 Thread-Compatible，不支持并发调用） | **否**（保持 `unique_ptr<Impl>`，已修正 `editor.hpp`/`player.hpp` 注释） |
| `L-02` | ✅ 已修复 | `editor/player` / `exporter` | `run_prewarm_loop` 漏 `session.reset()`；`run_export_video_token` 晚于 `notify_all()` 释放 `PlayerGraph` | **否**（分别补 `session.reset()` 与 `graph.reset()`） |
| `L-03` | ✅ 已修复 | `editor/exporter` / `video` / `grabber` | `run_export()` 局部对象早于 `detach_sink()` 析构、早退漏解绑；`VideoPipeline` 释放顺序反转；`~Grabber::Impl()` 漏 `deactivate()` | **否**（RAII scope guard + 保活旧 adapter + `~Impl()` 兜底） |
| `L-04` | ✅ 已修复 | `platform/windows` | `Win32Window` `GWLP_USERDATA` 裸 `Impl*` + 跨线程 `DestroyWindow()` 静默失败 + 非原子 `vulkan_attached` | **是**（`shared_ptr<Impl>` 保活至 `WM_NCDESTROY` + 跨线程 `WM_CLOSE` + 清回调 + `atomic<bool>`） |
| `L-05` | ✅ 已修复 | `platform/macos` | `CocoaWindow` 非主线程析构先于 `dispatch_async` 释放 `impl_`，导致定时器泄漏与非主线程 AppKit 析构 | **是**（先清回调，非主线程析构强捕获 `shared_ptr<DesktopWindowImpl>` 投递主队列） |
| `L-06` | ✅ 已修复 | `pipeline/prefetch` / `editor` | `PacketPrefetcher` 跨 `co_await` 悬垂 `this->state_`、`seek()`/`flush()` 漏判 `stopped`；重审挖出 `RealClipDecodeSession::close()` 与并发 `abort_in_flight()`/`configure_decoder()` 无锁撞车 UAF | **否**（`RealClipDecodeSession` 增 `lifecycle_mutex_` + 三段式无锁等待 `close()`；`PacketPrefetcher` 协程持局部 `shared_ptr<State>` 并补 `stopped` 校验；全流程已由 `SerialExecutor` 兜住 `read_once`，无需污染公有签名） |
| `L-07` | ✅ 已修复 | `platform/vulkan` | `~VulkanGpuContext::Impl()` 先毁 `VkDevice` 后析构 `gpu_pool`；`VulkanTextureStorage` 持裸 `VkDevice` | **内部拆壳是**（`~Impl()` 先 `gpu_pool.stop()`；内部拆纯句柄壳 `shared_ptr<VkDeviceHolder>` 不含线程池，公有接口零改动） |
| `L-08` | ✅ 已修复 | `platform/apple` | `~MetalGpuContext::Impl()` 先释 Metal 对象后析构 `gpu_pool`；`clear_pools()` 未等待 `addCompletedHandler` 与 `present_metal_texture` | **否**（`~Impl()` 先 `gpu_pool.stop()` + `CompletionTracker` RAII 计数排空全部 `addCompletedHandler`） |
| `L-09` | ✅ 已修复 | `core/coroutine` | `CoroutineFramePool` `BlockHeader::pool` 存裸指针（已补齐侵入式引用计数 `FramePoolState` 保活并加单测验证） | **侵入式引用计数**（仅借出态持引用，归还前先置空，零稳态分配、绝对无环） |
| `L-10` | ✅ 已修复 | `editor` / `core` | `attach_surface(VideoSurface&)`、`EditorRuntime::metrics`、`EditorConfig::asset_opener` 在超时收尸、`clone()` 或移动端 Surface 回收后可能悬垂 | **是**（已全部收敛为 `shared_ptr` 共享所有权：`VideoSurface`/`IAudioOutput`/`AssetOpener`/`Metrics`/`MetricsSink`） |
| `L-11` | ✅ 已修复 | `editor/audio` | `AudioTrackDecoder::sources_` 裸引用指向 `content_snapshot_.sources`，`decode()` 按 `[this, &request]` 捕获 | **是**（`shared_ptr<const SourceTable>` 快照 + `TrackPullFn`/`decode` 移动移交 `AudioRequest` 零拷贝） |
| `L-12` | ✅ 已修复 | `core/runtime` / `pipeline` | `run_on` 捕获 `&token` 与 `this->name_` 视图；`~PreviewSink()` 释放后 `run_on` 尾段仍读 `name_`；`ClipDecoder::metrics_` 非原子 | **否**（`run_on` 仅按值传 `TokenContext`、`PreviewSink` 名称移入 `PacerState` 保活、`metrics_` 改原子） |
| `L-13` | ✅ 已修复 | `platform/apple` / `macos` | `VideoToolbox` `reset_session()` 漏等异步帧；`CocoaSurface` 无锁读写 `metal_ctx_`；`CGDataProvider` 零拷贝指 `front.data()` | **部分是**（VT 补 `WaitForAsynchronousFrames` + 清 `cv_pool_`；`CocoaSurface` 加锁拷 `shared_ptr`；`CGDataProvider` 挂 `shared_ptr` COW 缓冲） |
| `L-14` | ✅ 已收口（`SequenceSpec` 暂缓） | `editor` / `core` | `VideoPipeline` 释放顺序反转（已随 `L-03` 修）；`TimerExecutor::run` 持锁清回调（已修）；`worker_`/`prepare`（按原则 1 关闭）；`SequenceSpec` 复合片段（暂缓） | **否**（`TimerExecutor` 移出锁外析构；`SequenceSpec` 启用跨帧缓存前再改） |

---

## 二、详细问题分析与整改方案

### A. 适合用 `std::shared_ptr` / `std::weak_ptr` 根治的隐患

#### `L-01`：`YACutPlayer::impl_` 跨线程无锁读写（✅ 已关闭：单线程宿主契约）
- **位置**：[player.hpp](../src/yacut/editor/player.hpp#L131-L133)、[player.cpp](../src/yacut/editor/player.cpp#L1676-L1863)
- **结论**：经确认，`YACutEditor` / `YACutPlayer` 对外契约为**单宿主线程访问**，不支持多线程并发调用（`apps/` 宿主均在单一 UI 线程调用）。因此不存在 `impl_` 跨线程读写竞态，**保持 `std::unique_ptr<Impl>`**（单改 `shared_ptr` 也不解决指针变量本身的竞争）。已修正 [player.hpp](../src/yacut/editor/player.hpp#L10-L12) 与 L102 注释以明确单线程契约，后续可顺手移除不再需要的 `facade_mutex_`。

#### `L-04`：`Win32Window` 跨线程 `DestroyWindow()` UAF 与非原子 `vulkan_attached`（✅ 已修复）
- **位置**：[win32_window.cpp](../src/yacut/platform/windows/win32_window.cpp#L534-L545)、[win32_window.cpp](../src/yacut/platform/windows/win32_window.cpp#L570-L796)、[win32_window.cpp](../src/yacut/platform/windows/win32_window.cpp#L856-L907)
- **现状**：
  1. `HWND` 通过 `GWLP_USERDATA` 持有裸 `DesktopWindow::Impl*`。`~DesktopWindow()` 直接调用 `DestroyWindow(hwnd)`，但 Win32 规定 **`DestroyWindow` 只能从创建该窗口的线程调用，跨线程调用会静默失败**。当超时收尸线程（`OrphanedSession`）持有最后一个 `std::shared_ptr<DesktopVideoSurface>` 并析构窗口时，`HWND` 仍然存活，但 `Impl` 已被释放，下一次 16ms `WM_TIMER` 或 `WM_PAINT` 必然在 `Impl::proc` 中 UAF。
  2. `self->vulkan_attached` 是普通 `bool`，在 `WndProc` 中无锁读取，而在 `attach_vulkan()` / `detach_vulkan()` 中跨线程写入（数据竞争）。
- **方案**：
  - `DesktopWindow::impl_` 改为 `std::shared_ptr<Impl>`；`GWLP_USERDATA` 存放堆分配的 `std::weak_ptr<Impl>*`（或随 `WM_NCDESTROY` 释放的 `std::shared_ptr<Impl>*`），`Impl::proc` 入口先 `lock()` 再访问；
  - `DesktopWindow::Impl` 记录 `creator_thread_id`，`~DesktopWindow()` 若不在创建线程，通过 `PostMessageW(hwnd, WM_CLOSE, ...)` 交回窗口线程销毁，并保活 `shared_ptr<Impl>` 直至 `WM_NCDESTROY`；
  - `vulkan_attached` 改为 `std::atomic<bool>`。

#### `L-05`：`CocoaWindow` 非主线程析构导致 `weak_ptr` 失效与 AppKit 跨线程释放（✅ 已修复，待 macOS 实机编测）
- **位置**：[cocoa_window.mm](../src/yacut/platform/macos/cocoa_window.mm#L970-L1026)
- **现状**：当 `~DesktopWindow()` 在后台线程（如 `OrphanedSession` 收尸线程）执行时，`close()` 向主队列异步投递仅持有 `std::weak_ptr<DesktopWindowImpl>` 的 block，随后 `~DesktopWindow()` 立即退出并销毁最后一个 `shared_ptr<DesktopWindowImpl>`。主队列 block 执行时 `weak.lock()` 失败，导致 `overlay_timer` 未停（永久循环强持有 `YACutPreviewView`）、`[window close]` 未调用，且 `NSWindow`/`NSView`/`NSTimer` 在非主线程被 ARC 析构（AppKit UB/崩溃）。
- **方案**：`~DesktopWindow()` 检测到 `![NSThread isMainThread]` 时，将 `std::shared_ptr<DesktopWindowImpl> impl = std::move(impl_)` **强捕获**进 `dispatch_async(dispatch_get_main_queue(), ...)`，确保关窗、停定时器、清空 delegate 与 `~DesktopWindowImpl()` 全部在主线程完成。

#### `L-06`：`PacketPrefetcher` 与 `RealClipDecodeSession` 并发关闭/打断生命周期（✅ 已修复）
- **位置**：[packet_prefetch.cpp](../src/yacut/pipeline/packet_prefetch.cpp#L275-L410)、[clip_decode_session.hpp](../src/yacut/editor/clip_decode_session.hpp#L285-L445)、[packet_prefetch_test.cpp](../tests/unit/packet_prefetch_test.cpp#L604-L700)
- **全流程复审结论**：
  1. 原先担心的 `PacketPrefetcher::read_once` 解引用已销毁 `source*` 在现有生产全流程中被 `ClipSessionManager`（`entry.in_flight == 0`）+ `SerialExecutor(io_exec_)` 串行哨兵（`abort -> yield_executor`）完整兜住，无需为了理论 TOCTOU 把 `IEncodedPacketSource&` 改成 `shared_ptr` 污染公有签名（且 `io_executor`/`consumer_executor` 严禁改 `shared_ptr`）；
  2. 顺全流程重审实际发现两处真并发 UAF：
     - `RealClipDecodeSession` 层：Player `abort_and_drain()`（control 线程）或 Exporter `cancel()`（宿主线程）通过 `for_each_session` 调 `abort_in_flight()`，与 `prewarm` 线程 `sync_window()` / `acquire_active()` 淘汰空闲会话调 `close()` 无锁并发（前者解引用 `packets_`/`demux_`，后者直接 `reset()` 释放；`warm_l0` 升级 `configure_decoder()` 与 `reader_seeks()`/`decoder_flushes()` 同理）；
     - `PacketPrefetcher` 层：`next()`/`seek()`/`flush()` 跨 `co_await` 后仍通过 `this->state_` 访问状态（若 `consumer_executor` 为线程池且挂起期间析构即 UAF），且 `seek()`/`flush()` 切到 `io_executor` 后未校验 `stopped`。
- **已落地**（公有接口零变更，严格无死锁）：
  - `RealClipDecodeSession` 新增 `lifecycle_mutex_`（严格加锁序 `configure_mutex_ -> lifecycle_mutex_ -> PacketPrefetcher::State::mutex`），`close()` 采用三段式（锁内置 `closing_` 并打断 IO → **锁外** `yield_executor(io_exec_)` 排空 → 锁内摘空成员指针、**锁外**按依赖逆序析构），同步保护 `abort_in_flight()` / `quiesce()` / `resume()` / `open_container()` / `configure_decoder()` / `reader_seeks()` / `decoder_flushes()`；
  - `PacketPrefetcher::next()` / `seek()` / `flush()` 入口先拷贝局部 `std::shared_ptr<State>`，`seek()`/`flush()` 入口及切至 `io_executor` 后均校验 `stopped` 短路返回 `cancelled`；新增单测 `DestroyWhileNextSuspendedOnThreadPoolDoesNotUaf` 与 `DestroyWhileSeekQueuedSkipsSourceSeek`。

#### `L-07`：`VulkanTextureStorage` 裸 `VkDevice` 与 `VulkanGpuContext` 析构顺序（✅ 已修复）
- **位置**：[vulkan_internal.hpp](../src/yacut/platform/vulkan/vulkan_internal.hpp#L31-L65)、[vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp#L75-L80)、[L244-L330](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp#L244-L330)、[vulkan_renderer_test.cpp](../tests/unit/vulkan_renderer_test.cpp#L414-L428)
- **已落地**（纯内部实现改造，公有头文件零变更）：
  1. `~VulkanGpuContext::Impl()` 最开头先调 `gpu_pool.stop()` 排空 GPU 工作线程，再 `drain_fences()`、停 `watcher_thread`、`clear_pools()` 与销毁槽位；
  2. 内部拆出纯句柄壳 `struct VkDeviceHolder`（仅管 `VkDevice` + `VkInstance`，**严禁包含线程池或监控线程**），由 `VulkanGpuContext::Impl` 与 `VulkanTextureStorage` 共享持有，新增单测 `VulkanRenderer.FrameRefOutlivingContextDestroysSafely` 验证池外 `FrameRef` 晚于上下文释放不崩；
  3. 不改动 `VulkanSwapchain` 公有构造函数（保持接口简洁，外部已由 `Win32Window::vulkan_renderer_owner` 保活）。

#### `L-09`：`CoroutineFramePool` `BlockHeader::pool` 裸指针（✅ 已修复）
- **位置**：[frame_allocator.hpp](../src/yacut/core/coroutine/frame_allocator.hpp#L21-L65)、[frame_allocator.cpp](../src/yacut/core/coroutine/frame_allocator.cpp#L10-L240)、[frame_allocator_test.cpp](../tests/unit/frame_allocator_test.cpp#L175-L189)
- **已落地**：将空闲链表拆入侵入式原子引用计数 `detail::FramePoolState`，`BlockHeader::state` 仅在借出态非空（`add_ref`），归还入空闲链表前严格先置空再 `release_ref()`，杜绝 `FramePoolState ↔ 空闲块` 循环引用且保持稳态 0 次堆分配；新增单测 `FrameAllocator.FramesOutlivingPoolDeallocateSafelyWithoutUaf` 覆盖脱离池生命周期析构路径。

#### `L-10` / `L-11`：跨克隆/超时收尸的业务对象裸指针（✅ 均已修复）
- **`attach_surface` + `EditorRuntime::metrics` + `EditorConfig::asset_opener`（`L-10` ✅ 已修复）**（[editor.hpp](../src/yacut/editor/editor.hpp#L58)、[editor.hpp](../src/yacut/editor/editor.hpp#L112)、[editor_runtime.hpp](../src/yacut/editor/editor_runtime.hpp#L63)、[metrics.hpp](../src/yacut/core/trace/metrics.hpp#L55)）：
  - 移除裸引用版 `attach_surface(VideoSurface&)` / `retarget_to_player(VideoSurface&)`，统一由 `std::shared_ptr<VideoSurface>` / `std::shared_ptr<IAudioOutput>` 共享所有权（`YACutPlayer::activate` 同步简化，超时收尸线程始终持有 `surface_owner`）；
  - `EditorConfig::asset_opener` 改为 `std::shared_ptr<draft::AssetOpener>`；
  - `YACutEditor::set_metrics` 改为 `std::shared_ptr<core::Metrics>`，`EditorRuntime` 新增 `metrics_owner` 并透传至 `clone()` 与收尸线程，`Metrics` 新增 `shared_ptr<MetricsSink>` 构造以同步保活 sink。
  - `apps/windows_preview`、`apps/macos_preview`、`media_extract.cpp` 及全部单测已完成迁移。
- **`AudioTrackDecoder::sources_`**（[audio_pipeline.cpp](../src/yacut/editor/audio_pipeline.cpp#L164)）：持裸引用指向 `AudioPipeline::content_snapshot_.sources`，改 `std::shared_ptr<const SourceTable>` 快照可消除 `compile()` 并发读写隐患，同时将 `AudioTrackDecoder::decode()` 的 `AudioRequest` 改为按值传递。
- **`SequenceSpec::compound_clips`**（[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp#L163-L175)）：共享指针节点内部却嵌裸 `const Timeline*` / `const EffectParams*`，未来启用复合片段缓存时应同步升级为 `std::shared_ptr<const Timeline>` / `std::shared_ptr<const EffectParams>`。

---

### B. 不应套 `shared_ptr`，应改 RAII / 析构顺序 / 同步的隐患

#### `L-02`：`run_prewarm_loop` 漏在 `guard.release()` 前释放 `session`（✅ 已修复）
- **位置**：[player.cpp](../src/yacut/editor/player.cpp#L318-L339)（对比 `run_token` L359、`run_refresh` L376、`run_audio_block` L388）
- **现状**：`run_prewarm_loop` 在 `co_return` 前先 `guard.release()` 再退出作用域释放 `session`。`guard.release()` 唤醒主线程后，主线程可立刻析构 `EditorRuntime`；因 `EditorRuntime` 成员声明顺序中 `control` 位于 `prewarm_pool` 之后，析构 `control` 时 `run_prewarm_loop` 栈帧可能还持有最后一个 `PlayerSession`，其成员 `Transport` 析构时会触碰已销毁的 `rt.control`。
- **方案**：在 `guard.release();` 之前补 `session.reset();`（同原理在 [exporter.cpp](../src/yacut/editor/exporter.cpp#L150-L161) `run_export_video_token` 递减 `in_flight` 前补 `graph.reset();`）。

#### `L-03`：`YACutExporter::Impl::run_export()` 栈对象早于 `detach_sink()` 析构（✅ 已修复）
- **位置**：[exporter.cpp](../src/yacut/editor/exporter.cpp#L817-L826)、[exporter.cpp](../src/yacut/editor/exporter.cpp#L870-L1065)、[exporter.cpp](../src/yacut/editor/exporter.cpp#L1154-L1157)
- **现状**：
  1. `attach_export_sink` 失败提前 `return` 时未调用 `graph->audio()->detach_sink()`，留下悬垂 `AudioCommitter*`；
  2. `resample_pool`、`black_pool` 与 `video_committer` 定义在 `if (has_video) { ... }` 内，在 L1065 离开作用域即被销毁，而 `graph->video().detach_sink()` 延迟到 L1154 才执行（中间穿插音频尾刷与编码器 flush，且并发 `cancel()` 可触碰 `graph`）。
- **方案**：在 `run_export()` 中为音频/视频汇点各挂一个局部 RAII scope guard，确保任何返回路径都先 `detach_sink()` 再析构 `VideoCommitter` / `black_pool` / `AudioCommitter`。同时修复 [video_pipeline.cpp](../src/yacut/editor/video_pipeline.cpp#L291-L299) `attach_export_sink` 中先 `presenter_adapter_.reset()` 后 `rebuild_sink()` 的顺序反转，并在 `~YACutGrabber::Impl()` 中补 `deactivate()` 兜底。

#### `L-08`：`MetalGpuContext` 析构顺序与 `addCompletedHandler` 排空缺口（✅ 已修复）
- **位置**：[metal_gpu_context.hpp](../src/yacut/platform/apple/metal_gpu_context.hpp#L52-L55)、[metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm#L198-L275)、[metal_color_convert_renderer.mm](../src/yacut/platform/apple/metal_color_convert_renderer.mm#L306-L315)、[metal_compositor_renderer.mm](../src/yacut/platform/apple/metal_compositor_renderer.mm#L144-L155)、[cocoa_window.mm](../src/yacut/platform/macos/cocoa_window.mm#L1469-L1480)、[cocoa_surface.cpp](../src/yacut/platform/macos/cocoa_surface.cpp#L105-L125)
- **已落地**：
  1. `ThreadPoolExecutor` 新增幂等 `stop()`，`~MetalGpuContext::Impl()` 最开头先 `gpu_pool.stop()` 排空 GPU 线程，再调 `clear_pools()` 并释放 Metal 对象；
  2. `MetalGpuContext` 新增 `track_command_completion()` RAII 计数守卫（由独立 `shared_ptr<CompletionTracker>` 保活，避免超时后回调 UAF），已接入色彩转换、合成与 `CAMetalLayer` 上屏全部 3 处 `addCompletedHandler`（先释 `FrameRef` 再归还计数），`clear_pools()` 在等完 `MTLSharedEvent` 后同步等待全部 CPU completion handler 归零。

#### `L-12`：`run_on`、`PreviewSink` 与 `ClipDecoder` 的异步引用捕获与非原子指标（✅ 已修复）
- **位置**：[run_on.hpp](../src/yacut/core/runtime/run_on.hpp#L30-L48)、[preview_sink.cpp](../src/yacut/core/runtime/preview_sink.cpp#L118-L123)、[clip_decoder.hpp](../src/yacut/pipeline/clip_decoder.hpp#L116)
- **现状**：
  1. `run_on` 按 `const TokenT&` 与 `std::string_view metric_name`（指向成员 `name_`）传参，配合外部 `[this, &token]` lambda，一旦调用方不立即 `co_await` 或提前析构对象即悬垂；
  2. `~PreviewSink()` 等待 `drive_paced()` 回调归零，但未等待挂在 `co_await *item->done` 上的 `consume()` 协程退栈，`consume()` 醒来在 `run_on` 尾段仍会读 `metric_name`；
  3. `ClipDecoder::metrics_` 是普通裸指针，而其余 sink/mixer 均已用 `std::atomic<Metrics*>`。
- **方案**：`run_on` 改为按值接收轻量 `TokenT`；将 `name` 移入 `PreviewSink::PacerState` 并追踪在途 `consume()`；`ClipDecoder::metrics_` 改为 `std::atomic<const core::Metrics*>`。

#### `L-13` / `L-14`：其余平台与线程同步细节（🟡 中危）
- **`VideoToolboxVideoDecoder::Impl::reset_session()`（✅ 已修复）**（[videotoolbox_decoder.cpp](../src/yacut/platform/apple/videotoolbox_decoder.cpp#L875-L918)）：已在 `VTDecompressionSessionInvalidate` 前补 `VTDecompressionSessionWaitForAsynchronousFrames(session_)` 并清理 `cv_pool_`。
- **`CocoaWindow` `CGDataProviderCreateWithData`（✅ 已修复）**（[cocoa_window.mm](../src/yacut/platform/macos/cocoa_window.mm#L660-L710)）：已将 `front`/`back` 升级为按需 COW 的 `shared_ptr<std::vector<std::uint8_t>>` 并挂接 provider release callback 保活。
- **`CocoaSurface` 跨线程锁保护（✅ 已修复）**（[cocoa_surface.hpp](../src/yacut/platform/macos/cocoa_surface.hpp#L68)、[cocoa_surface.cpp](../src/yacut/platform/macos/cocoa_surface.cpp#L50-L120)）：已加 `renderer_mutex_` 保护并在 `present()` 内拷出局部 `shared_ptr<IRenderer>` 锁外提交。
- **`YACutExporter::Impl::worker_`**（[exporter.cpp](../src/yacut/editor/exporter.cpp#L317-L379)）：按原则 1（外部串行同步契约）已关闭，无并发调用；`YACutPlayer::Impl::prepare()` 与 `shutdown()` 同理关闭。
- **`TimerExecutor::run` 关闭清理（✅ 已修复）**（[timer_executor.cpp](../src/yacut/core/executor/timer_executor.cpp#L131-L147)）：已将 `callback` 移至局部 `dropped_callbacks` 在 `lock.unlock()` 后析构，避免自死锁。

---

## 三、刻意保持裸指针 / 引用的安全区与架构禁区（严禁盲目 `shared_ptr`）

| 区域 | 代表位置 | 为什么安全 / 为何严禁改 `shared_ptr` |
| :--- | :--- | :--- |
| **线程池 / 执行器任务内的执行器引用** | `EditorRuntime::{pool,audio_pool,prewarm_pool}`、`VulkanGpuContext::gpu_pool/watcher_thread`、`MetalGpuContext::gpu_pool`、`SerialExecutor::base_`、`PacketPrefetcher::{io,consumer}_executor` | **绝对禁区（自 `join` 死锁）**：若跑在工作线程上的协程/任务持有所属线程池的最后一个 `shared_ptr`，任务收尾释放计数会在 worker 线程内调用 `~ThreadPoolExecutor()` → `worker.join()`，触发自死锁或 `resource_deadlock_would_occur`。线程池所有权必须留在控制面或独立收尸线程（`OrphanedSession`）中。 |
| **实时音频硬件回调** | [player.cpp](../src/yacut/editor/player.cpp#L701-L724)、[wasapi_audio_output.cpp](../src/yacut/platform/windows/wasapi_audio_output.cpp)、[coreaudio_output.cpp](../src/yacut/platform/macos/coreaudio_output.cpp)、[audio_output.hpp](../src/yacut/hal/audio_output.hpp#L36) | **绝对禁区（RT 音频规范）**：OS 音频渲染线程严禁加锁、堆分配或触发任意对象析构。当前由 `WASAPI::stop()/close()` 线程同步停机与 `AudioQueueStop/Dispose(..., true)` 同步排空保证裸指针安全，不得改 `shared_ptr`。 |
| **`IRenderer` ↔ `VideoSurface` 方向约束** | [win32_window.cpp](../src/yacut/platform/windows/win32_window.cpp#L866)、[cocoa_surface.hpp](../src/yacut/platform/macos/cocoa_surface.hpp#L64) | **循环引用禁区**：窗口/Surface 已经强持有 `std::shared_ptr<hal::IRenderer>`，绝不能让 `IRenderer`、`PlayerGraph` 或 `PlayerSession` 反向强持有 `VideoSurface`。 |
| **协程热路径 Awaiter 与已受控的载荷指针** | `Task::promise_type`、`ScheduleAwaiter`、`WhenAllState`、`BufferHandle::slot_`、`EncodedPacket::data`、`GpuTexture::native_texture`、`FFmpeg` PIMPL 内 `AV*` 指针 | `BufferHandle` 已有 `PoolState` 存活期强引用、`EncodedPacket` 已有 `owner`、`AV*` 指针由私有 PIMPL RAII 独占；热路径 Awaiter 上 `shared_ptr` 只会白增原子引用计数开销。 |

---

## 四、建议的分批落地顺序

1. **第一批（P0 确定性竞态与 UAF，改动小、收益最高 — ✅ 已落地）**：
   - ~~`L-01`~~（已关闭：确认外部串行同步契约，已修正 [editor.hpp](../src/yacut/editor/editor.hpp) 与 [player.hpp](../src/yacut/editor/player.hpp) 注释）；
   - ✅ `L-02`：`run_prewarm_loop` 补 `session.reset()`、`run_export_video_token` 补 `graph.reset()`；
   - ✅ `L-03`：`YACutExporter::Impl::run_export()` 补音视频 RAII `detach_sink` 守卫 + 修复 `VideoPipeline::attach_*_sink` 顺序 + `~YACutGrabber::Impl()` 补 `deactivate()`；
   - ✅ `L-04` / `L-05`：`Win32Window`（`shared_ptr<Impl>` 保活至 `WM_NCDESTROY` + 跨线程 `WM_CLOSE` + 清回调 + `atomic<bool> vulkan_attached`）与 `CocoaWindow`（先清回调 + 非主线程析构强捕获投递主队列）。
2. **第二批（P1 GPU/Pipeline 生命周期加固 — ✅ 已落地）**：
   - ✅ `L-06`：`RealClipDecodeSession` 增 `lifecycle_mutex_` + 三段式无锁等待 `close()`；`PacketPrefetcher` `next()`/`seek()`/`flush()` 局部持有 `shared_ptr<State>` 并补 `stopped` 校验；
   - ✅ `L-07` / `L-08`：`VulkanGpuContext` / `MetalGpuContext` `~Impl()` 先停 `gpu_pool`、`VulkanTextureStorage` 拆 `VkDeviceHolder`、`Metal` completion handler 计数排空；
   - ✅ `L-12` / `L-13`：`run_on` 传值 `TokenContext`、`PreviewSink` 名称移入 `PacerState`、`ClipDecoder::metrics_` 原子化、`VideoToolbox` `WaitForAsynchronousFrames`、`CocoaSurface` 加锁、`CGDataProvider` COW `shared_ptr` 缓冲。
3. **第三批（P2 潜伏项 — ✅ 已收口，余项已回写 `known_issues.md`）**：
   - ✅ `L-09`：`CoroutineFramePool` 拆侵入式原子引用计数 `detail::FramePoolState`；
   - ✅ `L-10` / `L-11` / `L-14`：`VideoSurface`/`IAudioOutput`/`Metrics`/`AssetOpener` 共享所有权、`AudioTrackDecoder` `SourceTable` 快照、`TimerExecutor` 锁外析构回调；
   - ⏸️ 挂起余项：`SequenceSpec::compound_clips` 并入 `ISSUE-09` 挂起；Apple/macOS 改动（`L-05`/`L-08`/`L-13`）待 macOS 实机编译与单测验证；`YACutPlayer::Impl::facade_mutex_` 可选清理。
