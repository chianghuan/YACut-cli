# YACut.CLI 生命周期、所有权与指针安全审计报告（2026-12-17）

> **审计日期**：2026-12-17  
> **审计基线**：`master`（commit `0774a50`，全量 326 个源码文件，覆盖 `src/yacut/{core,pipeline,editor,ffmpeg,hal,platform,draft}/`）  
> **审计方式**：基于 2026-12-17 当前源码**从零独立全量重审**，聚焦对象所有权、非拥有裸指针/裸引用、C++20 协程帧与捕获生命周期、异步回调排空、无锁并发内存序，以及 GPU（Metal / Vulkan）/ FFmpeg / 平台音频与外部显存资源生命周期。  
> **关联文档**：性能瓶颈与能力缺口另见 [known_issues_2026-12-17.md](known_issues_2026-12-17.md)。

---

## 1. 审计范围、方法与执行摘要

### 1.1 审计范围与方法

本次审计按模块边界对全仓 7 个核心目录逐层排查：

| 模块目录 | 重点审计对象 |
| :--- | :--- |
| `src/yacut/core/` | `Task` / `when_all` / `detached` / `CoroutineFramePool`、`TimerExecutor` / `ThreadPoolExecutor` / `SerialExecutor`、`FrameRef` / `FrameBufferPool`、`SpscAudioRingBuffer`、`PreviewSink` / `AudioSink`、`RenderPlan` / `SequenceSpec`、`OcioColorBackend`、`BackendRegistry` |
| `src/yacut/pipeline/` | `ClipDecoder`、`PacketPrefetcher`、`ClipDemuxer`、`ClipSessionManager`、`LottieAnimationDecoder` / `SvgImageDecoder` |
| `src/yacut/editor/` | `YACutPlayer`（`PlayerSession` / `InFlightGuard` / Reaper）、`RealClipDecodeSession`、`YACutExporter`、`YACutGrabber` / `MediaGrabber`、`ops/*` |
| `src/yacut/hal/` | `GpuTexture` / `to_texture_payload` / `texture_storage_cast`、`ExternalPlatformBufferBox` |
| `src/yacut/ffmpeg/` | `FFmpegHwVideoEncoder`、`FFmpegLinuxHwVideoDecoder`（VA-API DMA-BUF）、`FFmpegD3D11VAVideoDecoder`（D3D11 NT Handle）、`MediaStreamReader`、`Muxer` |
| `src/yacut/platform/` | Apple（`MetalGpuContext` / `CocoaMetalPresenter` / `VideoToolboxVideoEncoder` / `CoreAudio`）、Vulkan（`VulkanGpuContext` / `vulkan_external_memory` / `vulkan_readback` / `VulkanSwapchain`）、Windows（`WASAPI` / `MediaFoundation` / `Win32`）、Linux（`ALSA`） |
| `src/yacut/draft/` | `draft_loader` / `draft_asset` 所有权传递边界 |

审计维度包括：
1. 静态模式扫描（`[&]` / `[this]` / `void*` / `reinterpret_cast` / `std::thread` / `CFRelease` / `__bridge` / `av_*` / `vkDestroy*`）；
2. 跨线程停机与析构序追踪（正常关停、取消打断、超时兜底、回调重入）；
3. 池化资源（帧池、纹理池、协程帧池、D3D11/IOSurface 共享池）的借出、异步占用、归还与异常早退路径。

### 1.2 执行摘要

- **整体结论**：当前代码库在核心运行时、播放器停机排空、帧池引用计数、协程帧池、无锁音频环缓与跨平台 GPU 句柄壳等关键基础设施上已建立严谨的所有权与生命周期不变量，**未发现活跃 P0 必现崩溃或已知释放后使用（UAF）缺陷**。
- **新发现与收口进展**：本次从零重审共识别 **3 项 P1 风险**、**3 项 P2 风险** 与 **4 项 Info 边界观察**。其中 `LA-01`~`LA-04` 与 `LA-06` 均已全面收口（`LA-01` 亦已于 2026-12-20 顺带将 `export_cv_pool` 容量放宽至 8）；`LA-05` 以「保留析构契约 + 装配点断言」止损；`LA-07` 中 3 项（`LA-07.1` 单点初始化、`LA-07.3` 线程成员锁内写、`LA-07.4` OCIO LUT 32 条 LRU 上限）已于 2026-12-20 收口，仅剩 `LA-07.2`（D3D11→Vulkan 跨 API 显式同步）留作长期演进观察。

| 编号 | 级别 | 类别 | 模块 | 问题简述 |
| :--- | :---: | :--- | :--- | :--- |
| `LA-01` | ✅ 已解决 | GPU/编码数据竞争 | `platform/apple` / `editor` | 已用 `sourceFrameRefCon` 保活 `FrameRef` 到编码回调，并在 `destroy_session()` 前 `CompleteFrames` 冲刷在途帧（2026-12-19 收口；2026-12-20 已将 `export_cv_pool` 容量放宽至 8） |
| `LA-02` | ✅ 已解决 | 裸指针生命周期 | `core/runtime/render_plan` | `SequenceSpec::timeline` 已升级为 `std::shared_ptr<const Timeline>`，快变 `EffectParams` 每帧独立传入，`CachedRenderPlanBuilder` 改用 `std::weak_ptr<const SequenceSpec>`（2026-12-18 收口） |
| `LA-03` | ✅ 已解决 | 线程发布竞态/自死锁 | `editor/grabber` / `media_grabber` | 已用启动门闩 + `batch_starting_` 发布线程；`wait_batch()`/回调内重启检测当前批处理线程并返回 `invalid_argument`（2026-12-19 收口） |
| `LA-04` | ✅ 已解决 | 资源池污染 | `platform/apple/metal` | `export_cv_traits` 创建失败路径已改为销毁半成品槽位并返回 `nullptr`，坏槽位不再回收到 `export_cv_pool`（2026-12-19 收口） |
| `LA-05` | 🟡 已止损 | 析构排空契约 | `pipeline/packet_prefetch` | 「析构不等待在途读」保留为显式契约；`RealClipDecodeSession::close()` 排空后新增 `in_flight == 0` 断言，把装配契约破坏转成可诊断失败（2026-12-19） |
| `LA-06` | ✅ 已解决 | 协程引用捕获 | `pipeline` / `core/runtime` | 5 处异步转发 lambda 与 `VideoPipeline`/`AudioPipeline`/`execute_render_plan` 均已改为按值持有；`render_plan_executor` 消除 `[&]()` 通配捕获并按值持有 `VideoToken`（2026-12-20 完全收口） |
| `LA-07` | ⚪ Info（3/4 已收口） | 边界观察 | `editor` / `ffmpeg` / `core` | `LA-07.1` ThorVG 初始化已收口至 `thorvg_init.hpp`、`LA-07.3` `worker_` 已纳入 `mutex_`、`LA-07.4` OCIO `lut_cache_` 已加 32 条 LRU 上限（2026-12-20）；剩余 `LA-07.2` D3D11→Vulkan 跨 API 显式同步留作长期观察 |

---

## 2. 已验证稳固的所有权与生命周期不变量

以下关键机制经逐行核验，在当前 2026-12-17 代码中所有权边界清晰、并发与停机序完备：

### 2.1 播放器共享会话壳、`InFlightGuard` 与超时收尸线程（Reaper）

- **代码位置**：[`src/yacut/editor/player.cpp`](../src/yacut/editor/player.cpp) 中的 `ControlChannel`、`PlayerSession`、`InFlightGuard`、`OrphanedSession` / `retire_orphaned_session` 与 `shutdown()` 排空及超时兜底逻辑。
- **已验证不变量**：
  1. **无主协程全覆盖守卫**：`run_token`、`run_refresh`、`run_audio_block`、`run_prewarm_loop` 全部在派发前同步构造 `InFlightGuard` 递增在途计数，退出或提前析构时在持局部 `std::shared_ptr<PlayerSession>` 状态下递减并 `notify_all()`，确保 `in_flight_mutex`/`in_flight_cv` 绝不在通知前析构。
  2. **双向解耦防 UAF 与防自死锁**：`PlayerSession` 仅持 `std::weak_ptr<ControlChannel>`，不持有 `EditorRuntime` 与 `VideoSurface` 的 `shared_ptr`；`Transport`（含 `EpochSource`）随 `PlayerSession` 存活，确保在途 `CancelView` 永不悬垂。
  3. **超时兜底不阻塞析构且不自 join**：若 `wait_all_drained(drain_timeout_)` 超时，`shutdown()` 将 `runtime`、`surface_owner` 与 `session` 打包进 `OrphanedSession` 移交独立 `std::thread(...).detach()` 收尸线程等待在途归零后再按 `session -> surface_owner -> runtime` 逆序拆除，杜绝 `ThreadPoolExecutor` 在自身工作线程上析构导致 `worker.join()` 自死锁；非托管裸指针 `surface` 在转交前显式置空（`player.cpp:716-719`）。

### 2.2 数据面引用计数帧句柄与帧池（`FrameRef` / `BufferHandle` / `FrameBufferPool`）

- **代码位置**：
  - [`src/yacut/core/runtime/frame_ref.hpp`](../src/yacut/core/runtime/frame_ref.hpp#L27-L77)
  - [`src/yacut/core/runtime/buffer_pool.hpp`](../src/yacut/core/runtime/buffer_pool.hpp#L36-L115)
  - [`src/yacut/core/runtime/buffer_pool.cpp`](../src/yacut/core/runtime/buffer_pool.cpp#L19-L110)
- **已验证不变量**：
  1. **零循环引用**：`BufferSlot::owner`（`std::shared_ptr<PoolState>`）仅在槽位借出态非空；引用计数归零归还空闲链表前由 `BufferHandle::release_current()` 移出局部变量并置空，杜绝 `PoolState <-> BufferSlot` 环引用。
  2. **池先析构、句柄后释放安全**：`~FrameBufferPool()` 仅调用 `state_->close()`（锁外销毁当前空闲链表，防止 `traits.destroy` 嵌套回调死锁），已借出的 `BufferHandle` 通过 `PoolState` 共享壳保活 `traits.destroy`/`traits.reset`，归零后自动销毁载荷与槽位。
  3. **锁外清理上游引用**：`PoolState::release()` 在持锁前于锁外执行 `traits.reset(slot.payload)`（`buffer_pool.cpp:86-88`），避免空闲槽位滞留上游 `FrameRef` 或反向钉住上游池。

### 2.3 纹理载荷类型安全转换（`to_texture_payload` / `texture_storage_cast`）

- **代码位置**：[`src/yacut/hal/renderer.hpp`](../src/yacut/hal/renderer.hpp#L92-L125)
- **已验证不变量**：
  - 所有后端纹理存储结构体（`MetalTextureStorage`、`ExportCvPixelBufferStorage`、`VulkanTextureStorage`、`CpuTextureStorage`、`ExportCpuTexture`）均公有继承 `hal::GpuTexture`；
  - 入池统一走 `hal::to_texture_payload(derived)`（`Derived* -> GpuTexture* -> void*`），通用消费者经 `FrameRef::as<hal::GpuTexture>()`（`void* -> GpuTexture*`）严格同型还原，后端经 `hal::texture_storage_cast<Derived>()` 合法向下转型，彻底消除非 standard-layout 结构体跨类型强转 UB，并保留完整 C++ RAII 成员（如 `std::shared_ptr`、`std::vector`、`id<MTLTexture>`）。

### 2.4 协程帧池与结构化并发（`CoroutineFramePool` / `WhenAllChildCoroutine` / `run_on`）

- **代码位置**：
  - [`src/yacut/core/coroutine/frame_allocator.cpp`](../src/yacut/core/coroutine/frame_allocator.cpp#L12-L180)
  - [`src/yacut/core/coroutine/when_all.hpp`](../src/yacut/core/coroutine/when_all.hpp#L34-L74)
  - [`src/yacut/core/runtime/run_on.hpp`](../src/yacut/core/runtime/run_on.hpp#L30-L65)
- **已验证不变量**：
  1. **协程帧池跨生命周期安全**：`CoroutineFramePool` 使用带侵入式原子引用计数的 `FramePoolState`；每个借出帧头 `BlockHeader`（16 字节对齐）持 1 次引用，池析构调用 `close()` 释放空闲块并 `release_ref()`，仍在途协程帧销毁时将块直接归还系统堆并 `release_ref()`，零 UAF / 零泄漏。
  2. **`when_all` 自毁无泄漏**：`WhenAllChildCoroutine::FinalAwaiter::await_suspend()` 先将 `next_to_resume` 拷贝至栈局部变量，再调用 `self.destroy()` 销毁自身协程帧并对称转移给父协程（或 `noop_coroutine()`），避免协程帧与 `WhenAllState` 泄漏。
  3. **`run_on` 参数保活**：`run_on()` 为非协程薄转发，立即按值提取轻量 POD `TokenContext` 并按值接管 `Fn` 移入 `run_on_impl` 协程帧，消除调用方临时 lambda 悬垂。

### 2.5 实时音频无锁环缓 Dekker 屏障（`SpscAudioRingBuffer`）

- **代码位置**：
  - [`src/yacut/core/runtime/spsc_audio_ring.hpp`](../src/yacut/core/runtime/spsc_audio_ring.hpp#L65-L78)
  - [`src/yacut/core/runtime/spsc_audio_ring.cpp`](../src/yacut/core/runtime/spsc_audio_ring.cpp#L15-L26)、[`src/yacut/core/runtime/spsc_audio_ring.cpp`](../src/yacut/core/runtime/spsc_audio_ring.cpp#L52-L150)
- **已验证不变量**：
  - 生产者 `write()` 与硬件实时回调消费者 `read_or_silence()` 入口均通过 `ActiveScope` 执行 `fetch_add(1, seq_cst)` 再检查 `resetting_.load(seq_cst)`；控制面 `reset()` 先置 `resetting_.store(true, seq_cst)` 再自旋等待 `active_readers_ == 0 && active_writers_ == 0` 后清零 `write_pos_`/`read_pos_`；
  - 严格构成 Dekker 全序屏障，保证实时音频回调线程全程无锁、无堆分配、无阻塞，且绝不会将历史高位读写指针覆写回已清零的缓冲；核心原子字段按 `alignas(128)` 隔离（覆盖 x86 64B 与 Apple Silicon 128B 缓存行）。

### 2.6 执行器、呈现汇点与解码会话停机排空

- **`TimerExecutor` 停机排空**（[`src/yacut/core/executor/timer_executor.cpp`](../src/yacut/core/executor/timer_executor.cpp#L38-L52)、[`timer_executor.cpp`](../src/yacut/core/executor/timer_executor.cpp#L130-L152)）：
  - `mutex_` 由 `std::shared_ptr<std::mutex>` 共享持有，确保外部 `TimerExecutor::Handle::cancel()` 即使晚于 `TimerExecutor` 析构也不发生 UAF；
  - 停机时 `run()` 将未到期普通回调移至局部 `dropped_callbacks` 并于**锁外析构**（防回调捕获对象析构反调 `Handle::cancel()` 自死锁），同时将未取消的挂起协程句柄全部补发至 `base_` 避免永久泄漏。
- **`PreviewSink` 回调排空**（[`src/yacut/core/runtime/preview_sink.cpp`](../src/yacut/core/runtime/preview_sink.cpp#L61-L93)、[`preview_sink.cpp`](../src/yacut/core/runtime/preview_sink.cpp#L138-L163)）：
  - 调度至 strand 的闭包仅捕获 `std::weak_ptr<PacerState>`，执行前持锁检查 `!aborted && owner != nullptr` 并递增 `active_callbacks`；`~PreviewSink()` 先 `abort()` 再置 `owner = nullptr` 并等待 `active_callbacks == 0`。
- **`RealClipDecodeSession` 三段式关闭**（[`src/yacut/editor/clip_decode_session.cpp`](../src/yacut/editor/clip_decode_session.cpp#L522-L564)）：
  - 先持 `lifecycle_mutex_` 置 `closing_` 并打断 `packets_`/`demux_`；再在锁外通过 `yield_executor(io_exec_)` 排空串行 IO 执行器；最后等待 `active_epoch_ops_ == 0`、摘空全部成员并在锁外按 `clip_decoder_ -> demux_ -> packets_ -> reader_ -> lottie_` 依赖逆序析构。

### 2.7 GPU、外部显存、导出封装与平台音频资源生命周期

- **Apple Metal & Cocoa 呈现**：
  - `MetalGpuContext::Impl::~Impl()`（[`src/yacut/platform/apple/metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm#L350-L437)）先停 `gpu_pool`，再按序等待 `MTLSharedEvent` timeline 到达、等待 `CompletionTracker` 全部 CPU 侧 `addCompletedHandler`（含 [`cocoa_metal_presenter.mm`](../src/yacut/platform/macos/cocoa_metal_presenter.mm#L279-L287) 中通过 `held_frame`/`guard_box` 保活的在途上屏帧）归零，最后清理纹理池并 `CVMetalTextureCacheFlush` + `CFRelease(cv_cache)`。
  - VideoToolbox 解码零拷贝导入 `CVPixelBufferRef`（[`metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm#L291-L313)、[`metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm#L676-L750)）在 `imported_cv_traits::reset` 中严格先 `CFRelease(cv_textures)`、置空 `planes`、再 `owner.reset()` 归还解码器 `CVPixelBuffer`；`CVMetalTextureCache` 配置 `10ms` 最大存活期并周期性 Flush，防止高频 Scrub 滞留 IOSurface 映射。
- **Vulkan GPU 与跨 API 外部显存**：
  - `VkDeviceHolder` 共享壳（[`src/yacut/platform/vulkan/vulkan_internal.hpp`](../src/yacut/platform/vulkan/vulkan_internal.hpp#L44-L59)）由 `VulkanGpuContext::Impl` 与所有 `VulkanTextureStorage` 共享持有，保证池外残留 `FrameRef` 晚于上下文析构时仍可合法调用 `vkDestroyImage`/`vkFreeMemory`。
  - `UploadSlot::held_target`（[`src/yacut/platform/vulkan/vulkan_gpu_context.cpp`](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp#L942-L947)）保活异步上传目标纹理至 fence 完成；`watcher_loop`（[`vulkan_gpu_context.cpp`](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp#L979-L1020)）在析构前完整排空 `pending_fences`。
  - 外部显存导入（[`src/yacut/platform/vulkan/vulkan_external_memory.cpp`](../src/yacut/platform/vulkan/vulkan_external_memory.cpp#L115-L125)、[`vulkan_external_memory.cpp`](../src/yacut/platform/vulkan/vulkan_external_memory.cpp#L168-L210)）：Linux DMA-BUF 正确执行 `::dup(fd)`（符合 Vulkan 接管导入 fd 规范，失败时 `::close(dup_fd)`）；Windows NT Handle 由 `SharedD3D11Slot`（[`src/yacut/ffmpeg/d3d11va_video_decoder.cpp`](../src/yacut/ffmpeg/d3d11va_video_decoder.cpp#L611-L635)）保持单边所有权；`ext_traits.reset` 先销毁 Vulkan 对象再释放 `owner` 与 `device_holder`，且 `VulkanTextureStorage::destroy_gpu_resources()`（[`vulkan_gpu_context.cpp`](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp#L221-L258)）遍历全部 4 个 plane 槽位，保证任意中间失败路径零泄漏。
- **Exporter 与平台音频后端**：
  - `run_export_video_token` 在递减 `signal->in_flight` 前显式 `graph.reset()`（[`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)），防止 `~EditorPipeline()` 在工作线程晚于 `~EditorRuntime()` 执行；封装收尾先 `muxer.close()` 释放句柄再 `atomic_replace_file()`（[`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)）。
  - CoreAudio 使用 `AudioQueueStop(queue_, true)` 同步停机保障回调不再访问 `fill_`/`user_`（[`src/yacut/platform/macos/coreaudio_output.cpp`](../src/yacut/platform/macos/coreaudio_output.cpp#L190-L198)）；WASAPI 将 COM 对象生命周期完全封闭在单一音频线程内，由 `SetEvent` + `thread_.join()` 有序清理（[`src/yacut/platform/windows/wasapi_audio_output.cpp`](../src/yacut/platform/windows/wasapi_audio_output.cpp#L172-L220)）；Linux ALSA 先置 `running_ = false` 并 `device_thread_.join()` 再调用 `pcm_drop` / `pcm_close` / `dlclose`（[`src/yacut/platform/linux/alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp#L203-L240)），避免非线程安全的 `snd_pcm_t*` 并发访问。

---

## 3. 发现的剩余隐患与修复建议

### `LA-01`（✅ 已解决 · 2026-12-19）：Apple 零拷贝导出 `CVPixelBuffer` 池化提前回收导致的写后读数据竞争

- **涉及文件**：
  - [`src/yacut/platform/apple/videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp#L797-L852)
  - [`src/yacut/platform/apple/metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm#L1231-L1365)
  - [`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp#L436-L450)
- **修复前问题分析**：
  1. `MetalGpuContext::export_platform_buffer()` 从 `export_cv_pool`（容量 4）借出一个 `ExportCvPixelBufferStorage`（内部持有可变 IOSurface 支持的 `CVPixelBufferRef`），用 Metal Compute Shader 写入 NV12/P010/P210 像素并等待 `[cmd waitUntilCompleted]` 后封装为 `core::FrameRef` 返回；
  2. `VideoCommitter::commit()` 将该 `FrameRef`（局部变量 `to_encode`）传给 `VideoToolboxVideoEncoder::submit_frame_ticks()`；
  3. `videotoolbox_encoder.cpp:838-839` 调用：
     ```cpp
     VTCompressionSessionEncodeFrame(session_, ext_pb, pts, duration, nullptr, nullptr, &info_flags);
     ```
     其中 `sourceFrameRefCon` 传入了 `nullptr`，**并未复制保活 `frame`（`core::FrameRef`）**；
  4. `commit()` 返回后，`to_encode` 析构，`BufferHandle` 引用计数立即归零，`ExportCvPixelBufferStorage`（及其 `CVPixelBufferRef`）立刻被归还到 `export_cv_pool` 空闲链表；
  5. 尽管 VideoToolbox 内部会对 `ext_pb` 执行 `CFRetain`（因此不会发生内存释放 UAF），但 `CVPixelBuffer` 内容是**可变的**。当 VideoToolbox 开启异步硬编或 B 帧重排（`allow_reordering_ == true`）时，下一帧调用 `export_platform_buffer()` 会从 `export_cv_pool` 再次取出同一个 `CVPixelBufferRef` 并通过 Metal Compute Shader 覆写同一 IOSurface，与 VideoToolbox 硬件编码器仍在读取的上一帧发生写后读数据竞争，导致导出视频出现静默画面撕裂、局部花屏或错帧。
- **修复记录（2026-12-19）**：
  1. `submit_frame_ticks()` 的 `platform_buffer` 分支现在用 `new (std::nothrow) core::FrameRef(frame)` 作为 `sourceFrameRefCon` 保活输入帧；分配失败或 `VTCompressionSessionEncodeFrame()` 返回失败时立即释放；
  2. `output_callback()` 在成功、丢帧和报错路径统一 `delete static_cast<core::FrameRef*>(source_frame_ref_con)`，确保编码回调完成前 `CVPixelBuffer` 不会回到 `export_cv_pool`；
  3. `destroy_session()` 在 `VTCompressionSessionInvalidate()` 前调用 `VTCompressionSessionCompleteFrames(..., kCMTimePositiveInfinity)`，冲刷所有在途帧，避免关闭会话时遗留保活对象。
- **后续优化（2026-12-20 已落地）**：已将 `metal_gpu_context.mm` 中 `export_cv_pool` 的 `max_retained` 从 `4` 放宽到 `8`，降低 B 帧重排窗口下的池抖动。

---

### `LA-02`（✅ 已解决 · 2026-12-18）：`SequenceSpec` 裸指针生命周期已收口

- **涉及文件**：
  - [`src/yacut/core/runtime/render_plan.hpp`](../src/yacut/core/runtime/render_plan.hpp#L185-L195)
  - [`src/yacut/core/runtime/render_plan.cpp`](../src/yacut/core/runtime/render_plan.cpp)
- **收口结论（2026-12-18）**：
  - `SequenceSpec::timeline` 已升级为不可变共享所有权 `std::shared_ptr<const Timeline>`，整个 `SequenceSpec` 通过 `SequenceSpecSnapshot = std::shared_ptr<const SequenceSpec>` 跨线程共享；
  - 快变 `EffectParams` 不再以裸指针保存在 `SequenceSpec` 中，改为每帧随 `EffectParamsVersion::acquire()` 快照独立传入；
  - `CachedRenderPlanBuilder` 已改用 `std::weak_ptr<const SequenceSpec>` 识别不可变快照同代复用，彻底消除裸指针悬空与 ABA 地址复用隐患。

---

### `LA-03`（✅ 已解决 · 2026-12-19）：`YACutGrabber` 与 `MediaGrabber` 异步批抓存在线程发布锁间隙竞态与回调自 join 死锁

- **涉及文件**：
  - [`src/yacut/editor/grabber.cpp`](../src/yacut/editor/grabber.cpp)
  - [`src/yacut/editor/media_grabber.cpp`](../src/yacut/editor/media_grabber.cpp)
  - [`src/yacut/editor/grab_common.hpp`](../src/yacut/editor/grab_common.hpp)（后续去重收敛的 `BatchWorkerController`）
- **修复前问题分析**：
  1. **线程发布锁间隙竞态**：两者的 `grab_batch_async()` 均先释放 `mutex_`，再在锁外启动捕获 `[this, ...]` 的 `std::thread worker(...)`，最后才重新加锁执行 `batch_thread_ = std::move(worker)`。若另一线程在锁间隙调用 `close()` / `deactivate()` / `wait_batch()`，由于 `batch_thread_` 尚未赋值，`wait_batch()` 会误判无在途线程而直接返回，随后 `close()`/`~Impl()` 销毁 `Impl`，而 `worker` 仍在后台访问 `this->mutex_`、`has_grabbed_`、`batch_running_` 等成员（UAF），且 `worker` 析构时未 join 将触发 `std::terminate()`。
  2. **完成回调自 join 死锁**：`worker` 结束前直接在自身线程调用用户回调 `on_finish(summary)`（`grabber.cpp:696`、`media_grabber.cpp:407`）。若宿主在 `on_finish` 内调用 `wait_batch()`、`close()`、`deactivate()` 或释放所属 `YACutGrabber`/`MediaGrabber` 对象，`wait_batch()` 会对当前线程执行 `to_join.join()`，抛出 `std::system_error(resource_deadlock_would_occur)`（在 `noexcept` 的 `close()`/`~Impl()` 中直接 `std::terminate()`）。
- **修复记录（2026-12-19）**：
  1. `grab_batch_async()` 引入启动门闩与 `batch_starting_` 状态，`wait_batch()` 会等待线程句柄发布完成，消除锁外构造 `std::thread` 的关闭竞态；
  2. `wait_batch()` 与 `grab_batch_async()` 都通过 `batch_thread_id_` 检测当前是否位于批处理线程；在 `on_finish` 内等待自身或再次启动批次会返回 `ErrorCode::invalid_argument`，不再自 join；
  3. `batch_running_` 保持到 `on_finish` 返回后再清除，`close()`/`deactivate()` 也会在批处理线程上提前返回，避免误拆资源；
  4. 新增回归测试 `YACutGrabber.WaitBatchAndRestartFromFinishReturnInvalidArgumentWithoutDeadlock` 与 `MediaGrabber.WaitBatchAndRestartFromFinishReturnInvalidArgumentWithoutDeadlock`。

---

### `LA-04`（✅ 已解决，2026-12-19 收口）：`MetalGpuContext::export_cv_traits` 创建失败时向帧池返回无效槽位

- **涉及文件**：
  - [`src/yacut/platform/apple/metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm#L1195-L1227)
  - [`src/yacut/platform/apple/metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm#L1278-L1285)
- **修复前问题分析**：
  - `export_cv_traits()` 的 `create` 回调在 `CVPixelBufferCreate()` 失败时没有销毁 `storage` 并返回 `nullptr`，而是返回了 `box.pixel_buffer == nullptr` 的半成品槽位；
  - `export_platform_buffer()` 在 line 1283 检测到 `dst->box.pixel_buffer == nullptr` 后报错返回，但 `handle` 析构会将该无效槽位回收到 `export_cv_pool` 空闲链表，导致后续 `acquire()` 持续命中同一无效槽位形成池污染。
- **收口结果（2026-12-19）**：
  - `create` 回调在 `rc != kCVReturnSuccess || pb == nullptr` 时 `delete storage; return nullptr;`，遵守 `BufferTraits::create` 返回 `nullptr` 表示分配失败的契约（[`src/yacut/core/runtime/buffer_pool.hpp`](../src/yacut/core/runtime/buffer_pool.hpp#L74-L76)）；
  - `FrameBufferPool::acquire()` 对 `create()` 返回 `nullptr` 直接返回无效句柄，因此瞬时显存压力只会让当次导出失败，下次 `acquire()` 会重新创建槽位，不再出现「该 key 永久失败」；
  - 该路径仅 Apple 平台编译，Windows 侧无构建验证，需在 macOS 实机回归时确认失败分支行为。

---

### `LA-05`（🟡 已止损，2026-12-19）：`PacketPrefetcher::~PacketPrefetcher()` 不等待在途 `read_once` 退出

- **涉及文件**：
  - [`src/yacut/pipeline/packet_prefetch.cpp`](../src/yacut/pipeline/packet_prefetch.cpp#L38-L44)
  - [`src/yacut/pipeline/packet_prefetch.cpp`](../src/yacut/pipeline/packet_prefetch.cpp#L146-L162)
  - [`src/yacut/editor/clip_decode_session.cpp`](../src/yacut/editor/clip_decode_session.cpp#L484-L528)
- **问题分析**：
  - `PacketPrefetcher::State` 持有非拥有裸指针 `IEncodedPacketSource* source`；`~PacketPrefetcher()` 仅设置 `stopped = true` 并唤醒 `waiter`，不等待已越过入口锁检查、正在 `io_executor` 上执行 `state->source->next(...)` 的在途无主协程返回；
  - 当前生产路径在 `RealClipDecodeSession::close()` 中先对串行 `io_exec_` 做了一次 `yield_executor` 排空，因此暂安全；但若未来单独复用 `PacketPrefetcher` 或绑定多线程 `Executor`，析构后立即销毁 `source` 将触发 UAF。
- **处置结果（2026-12-19，止损而非完全收口）**：
  - 复核确认「析构时 `in_flight > 0`」是**既定合法状态**（只要 `source` / `io_executor` 生命周期长于本对象），并非缺陷判定依据；`tests/unit/packet_prefetch_test.cpp` 的 `DestructorSkipsQueuedReadOnceWithoutTouchingSource` 正是该契约的回归保护，因此在析构内断言 `in_flight == 0` 会与该契约冲突；
  - 断言改放在真正承担排空责任、且能自证装配序的位置：`RealClipDecodeSession::close()` 在 `yield_executor(io_exec_)` 排空且 `active_epoch_ops_ == 0` 后断言 `demux->in_flight() == 0`，把「装配层未排空即析构」转成可诊断的断言失败，而不是静默 UAF；
  - **残留风险**：脱离 `RealClipDecodeSession` 独立装配 `PacketPrefetcher` 时仍无自证手段，需要后续把 `source` 升级为 `std::weak_ptr` 或引入显式 `drain()` 契约才能真正消除。

---

### `LA-06`（✅ 已解决，2026-12-20 完全收口）：协程转发接口按引用捕获 `const VideoToken&` / `const AudioRequest&`

- **涉及文件**：
  - [`src/yacut/pipeline/clip_decoder.cpp`](../src/yacut/pipeline/clip_decoder.cpp#L236-L250)
  - [`src/yacut/core/runtime/export_sink.cpp`](../src/yacut/core/runtime/export_sink.cpp#L40-L49)（复核时新增）
  - [`src/yacut/core/runtime/audio_sink.cpp`](../src/yacut/core/runtime/audio_sink.cpp#L38-L46)、[`audio_sink.cpp`](../src/yacut/core/runtime/audio_sink.cpp#L78-L86)
  - [`src/yacut/core/runtime/audio_mixer.cpp`](../src/yacut/core/runtime/audio_mixer.cpp#L62-L72)（复核时新增）
  - [`src/yacut/editor/video_pipeline.hpp`](../src/yacut/editor/video_pipeline.hpp#L68-L70)、[`src/yacut/editor/audio_pipeline.hpp`](../src/yacut/editor/audio_pipeline.hpp#L68-L70)
  - [`src/yacut/core/runtime/render_plan_executor.hpp`](../src/yacut/core/runtime/render_plan_executor.hpp)、[`src/yacut/core/runtime/render_plan_executor.cpp`](../src/yacut/core/runtime/render_plan_executor.cpp)
- **修复前问题分析**：
  - 转发接口内部调用 `core::run_on()` 时以 `[this, &token, ...]` / `[this, &request, ...]` 按引用捕获入参，而该 lambda 要等 `co_await schedule_on(executor)` 之后才被调用；
  - `VideoPipeline::execute` / `AudioPipeline::execute` / `execute_render_plan` 本身是协程，却用 `const&` 接收 token/request——协程帧对引用参数只保存引用，`co_await execute(make_token())` 会直接悬垂；
  - 当前全部调用方都在单个 `co_await` 完整表达式内挂起等待，实参存活期恰好覆盖子协程，因此未触发；但把返回的 `Task` 存入容器交由 `when_all()` 并发执行、或传入临时对象后延迟 `co_await` 都会解引用悬垂引用。
- **收口结果（2026-12-19 ~ 2026-12-20）**：
  - 5 处异步转发 lambda 全部改为按值持有入参：`ClipDecoder::decode`、`ExportSink::consume`、`RealtimeAudioSink::consume`、`OfflineAudioSink::consume`、`AudioMixer::mix`（后四者先按值取出 `TokenContext` 再 `std::move`，避免实参求值顺序造成 use-after-move）；
  - `VideoPipeline::execute(core::VideoToken)`、`AudioPipeline::execute(core::AudioRequest)` 与 `execute_render_plan(..., VideoToken, ...)` 均改为按值入参，从类型层面堵住“传临时对象给协程引用参数”的入口；
  - `render_plan_executor.cpp` 中 `FrameEvalContext::token` 改为按值持有，`run_on` 回调消除 `[&]()` 通配捕获，改为显式捕获 `[ctx, node_ptr = &node, inputs_vec = std::move(inputs)]()`；
  - 音频链改为 move 语义：`player.cpp` 的 `run_audio_block` 把按值持有的 request `std::move` 给管线，管线 `mix` 处保留一次拷贝（末端 Sink 仍需同一份 request），`consume` 处 `std::move`，因此每块音频最多一次小对象拷贝，无额外分配。

---

### `LA-07`（⚪ Info · 3/4 已于 2026-12-20 收口）：边界约束与长期演进观察

1. **ThorVG 进程级静态析构顺序约束（✅ 已统一单点初始化 · 2026-12-20）**（[`src/yacut/pipeline/thorvg_init.hpp`](../src/yacut/pipeline/thorvg_init.hpp)）：已将 `lottie_decoder.cpp` 与 `svg_image_decoder.cpp` 中重复的 `ensure_thorvg_initialized()` 收口为单一共享内联函数，保证全进程只触发一次 `tvg::Initializer::init(0)` / `term()`。当前 Lottie/SVG 解码器均为实例级所有权（早于静态析构）；后续若引入进程级缓存，仍须确保在 `term()` 之前释放。
2. **D3D11VA → Vulkan 外部共享纹理跨 API 同步边界（⚪ 长期观察）**（[`src/yacut/ffmpeg/d3d11va_video_decoder.cpp`](../src/yacut/ffmpeg/d3d11va_video_decoder.cpp#L689-L697)）：当前 `CopySubresourceRegion` 后仅调用 `device_context->Flush()` 即交付 NT Handle 给 Vulkan 采样，依赖同适配器 WDDM 隐式同步；多 GPU 或高并发调度场景下建议补齐 `IDXGIKeyedMutex` 或 D3D11/Vulkan 外部 Timeline Semaphore。
3. **`YACutExporter::Impl::start()` 线程成员写保护（✅ 已收口 · 2026-12-20）**（[`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)）：`join_worker()` 与 `start()` 已改为在 `mutex_` 内摘取旧 `worker_`（仅锁外 `join()`），随后重新持 `mutex_` 构造新的 `worker_ = std::thread([this] { run_export(); })`，彻底消除锁外读写 `worker_` 的隐患。
4. **OCIO LUT 缓存上限治理（✅ 已收口 · 2026-12-20）**（[`src/yacut/core/ocio_color_backend.cpp`](../src/yacut/core/ocio_color_backend.cpp)）：已为 `OcioColorBackend::lut_cache_` 增加 32 条有界 LRU（`kMaxCachedLuts = 32`），在 `cache_mutex_` 保护下按最近使用顺序淘汰，防止长会话切换 `display/view` 组合导致内存无限增长。

---

## 4. 2026-12-18 增量审计补充（`.yafx` 特效包、Lua 5.4 沙箱与 Phase 5 Multi-Pass）

针对 2026-12-18 落地的 `.yafx` Phase 1–5 全链路（[`src/yacut/effect/`](../src/yacut/effect/)、[`src/yacut/editor/effect_gpu_cache.hpp`](../src/yacut/editor/effect_gpu_cache.hpp)、[`src/yacut/editor/ops/transition_op.cpp`](../src/yacut/editor/ops/transition_op.cpp)、[`src/yacut/hal/renderer.hpp`](../src/yacut/hal/renderer.hpp) 及 Metal/Vulkan 自定义着色器后端），完成了独立所有权、协程/GPU 异步生命周期与 ASan/UBSan/TSan 回归审计（**0 项 Critical 缺陷**）：

> **持续自动化门禁更新（2026-12-20）**：项目现已正式落地 `asan-ubsan`、`tsan`、`fuzz` 三档 CMake 预设、抑制基线 [`tests/lsan.supp`](../tests/lsan.supp) / [`tests/tsan.supp`](../tests/tsan.supp) 以及 Linux CI `sanitizers-and-fuzz` 门禁（覆盖 ASan+UBSan+LSan、TSan 与 6 个 LibFuzzer 目标），全量回归均已通过。

1. **Lua 5.4.7 `longjmp` 安全边界（`EvalCallContext`）**（[`src/yacut/effect/lua_effect_evaluator.cpp`](../src/yacut/effect/lua_effect_evaluator.cpp)）：
   - 所有可能触发 Lua 内部 `longjmp`（如 OOM、指令超限 hook、脚本 `error()`）的求值流程统一收口于 `lua_pcall` 保护的 `protected_eval_entry` 中；
   - 全部 C++ RAII 对象（`EffectEvalPlan`、`produced_rts`、临时字符串缓冲 `scratch` 与 `detail_error`）均托管在调用方栈帧的 `EvalCallContext` 中经 lightuserdata 传入，避免 Lua `longjmp` 跳过 C++ 局部析构造成内存泄漏或 UB；同时以 C++ `try/catch(...)` 拦截宿主异常防穿透 C 边界，显式调用 `lua_checkstack` 保障多 Pass 嵌套表（`passes → inputs / uniforms`）栈安全，并在每次调用结束立即 `lua_settop(L, 0)` + 增量 GC；
   - 每个 `OpContext` 独立持有 `LuaEffectParamEvaluator` 实例（不跨线程共享 `lua_State`），配合 `sandbox_alloc`（2 MiB 内存硬限与高水位重置）和可重武装 `instruction_limit_hook`（触限后切为步长 1，防 `pcall`/`xpcall` 吞错逃逸），8 线程 TSan 压测与 ASan/UBSan 均零告警。
2. **`EffectGpuCache` 与 `ICustomShaderRenderer` 句柄所有权与析构序**（[`src/yacut/editor/effect_gpu_cache.hpp`](../src/yacut/editor/effect_gpu_cache.hpp)、[`src/yacut/editor/effect_gpu_cache.cpp`](../src/yacut/editor/effect_gpu_cache.cpp)）：
   - `hal::ShaderProgramHandle` 为值类型单调整数 ID，底层 `MTLRenderPipelineState` / `VkPipeline` + `VkDescriptorSetLayout` 全部由 `ICustomShaderRenderer` 内部表持有并在渲染器析构（早于 `MTLDevice` / `VkDevice`）时统一释放；
   - `EffectGpuCache` 按 `(package_sha256, shader_name, output_format)` 缓存程序句柄，按有界 LRU（默认上限 64 条 / 64 MiB）管理静态素材纹理 `FrameRef`，并在 `OpContext::shutdown()` / 析构期显式调用 `clear()` 早于 `IRenderer` 卸载释放，杜绝悬空句柄或跨上下文析构倒置。
3. **Phase 5 Multi-Pass 中间 RT 生命周期、死 RT 提前释放与空闲池裁剪**（[`src/yacut/editor/ops/transition_op.cpp`](../src/yacut/editor/ops/transition_op.cpp)、[`src/yacut/platform/apple/metal_custom_shader_renderer.mm`](../src/yacut/platform/apple/metal_custom_shader_renderer.mm)、[`src/yacut/platform/vulkan/vulkan_custom_shader_renderer.cpp`](../src/yacut/platform/vulkan/vulkan_custom_shader_renderer.cpp)）：
   - **乒乓覆写与异步 GPU 保活安全**：每个 Pass 输出均先从 `IGpuContext::texture_pool()` 借出全新 `FrameRef`，提交渲染期间 Metal 后端在 `CommandBuffer` 完成回调 `held` 列表中、Vulkan 后端在 `CommandSlot::held_frames` 中持续保活全部输入与输出 `FrameRef` 直至 GPU 执行完成；因此即使 `intermediate_rts["rt_ping"] = new_frame` 覆写同名键（含同 Pass 自引用读取旧 `"rt_ping"` 并写入新 `"rt_ping"`），旧纹理引用计数绝不会早于 GPU 完成归零，无读写竞争或 UAF；
   - **死 RT 提前释放（Early Dead-RT Release）**：`TransitionOp` 在循环前预计算每个 `"rt_*"` 的最后消费 Pass 索引，单 Pass 完成后立即擦除 `last_use <= pass_idx` 的中间 RT 并归还纹理池（异常/早退同样由局部 `intermediate_rts` 析构兜底归还），显著压缩多 Pass（上限 16 Pass）峰值显存；
   - **动态 `pass.scale` 下的空闲池裁剪（Idle Pool Trimming）**：为防止脚本每帧连续改变 `scale` 导致 `MetalGpuContext::texture_pool()` / `VulkanGpuContext::texture_pool()` 按 `(format, width, height)` 累积过多闲置纹理缓冲，池列表通过上限治理（`kMaxTexturePools = 64`）在超限时清空最久未用池的已保留空闲缓冲而不销毁 `FrameBufferPool` 对象本身，在控制 VRAM 水位的同时保持所有 `FrameBufferPool&` 引用的完整生命周期安全。

---

## 5. 2026-12-22 增量审计补充（跨平台生命周期恢复、断点续导与 iOS 后台保活）

针对 `master`（`98fd95a`）落地的跨平台生命周期恢复（Phase 1–3）、Segment-Checkpoint 断点续导与 iOS 宿主后台导出保活，完成了新增所有权、锁序与异步回调收束不变量的核验：

1. **`YACutEditor::RuntimeEventHub`（`std::shared_ptr`）锁外投递与 `OrphanedSession` 生命周期隔离**（[`src/yacut/editor/editor.cpp`](../src/yacut/editor/editor.cpp)、[`src/yacut/editor/player_state.cpp`](../src/yacut/editor/player_state.cpp)、[`src/yacut/editor/player_session.cpp`](../src/yacut/editor/player_session.cpp)）：
   - `YACutEditor` 以 `std::shared_ptr<RuntimeEventHub> runtime_events_` 托管宿主注册的 `RuntimeEventCallback` 及 `std::atomic<bool> device_lost_pending`；注册给 `YACutPlayer` 的转发闭包按值捕获 `hub = runtime_events_` 而非裸 `this`；
   - `RuntimeEventHub::dispatch()` 与 `PublishedState::notify_runtime_event()` 均仅持短锁拷贝回调副本，随即释放互斥锁并在**锁外**执行回调，防止宿主回调访问编辑器状态或重入造成锁嵌套死锁；
   - `~YACutEditor()` 在 `release_resources()` 之前先调用 `runtime_events_->set_callback(nullptr)` 切断宿主回调；即使停机排空极端超时触发 `OrphanedSession` 转交独立收尸线程（`retire_orphaned_session`），任何残留事件只会落入已清空回调的 `shared_ptr<RuntimeEventHub>`，绝不悬垂访问已销毁的 `YACutEditor` 或宿主对象。
2. **`EffectGpuCache::trim_textures()` / `trim_for_renderer()` 锁序与锁外释放（Outside-Lock Eviction）**（[`src/yacut/editor/effect_gpu_cache.cpp`](../src/yacut/editor/effect_gpu_cache.cpp)、[`src/yacut/editor/editor_pipeline.cpp`](../src/yacut/editor/editor_pipeline.cpp)）：
   - `EffectGpuCache` 在构造与析构时向进程级 `EffectGpuCacheRegistry` 注册与反注册自身，使 `YACutEditor::trim_memory()` / `EditorPipeline::trim_caches()` 经 `EffectGpuCache::trim_for_renderer(renderer)` 按渲染器精准裁剪 `.yafx` 静态素材纹理 LRU 缓存而不卸载已加载着色器管线；
   - **单向锁序**：全链路严格遵循 `EffectGpuCacheRegistry::mutex → EffectGpuCache::mutex_`（`~EffectGpuCache()` 先持 `reg.mutex` 摘除实例并释锁，再单独调用 `clear()` 获取 `mutex_`，不存在反向加锁，杜绝 ABBA 死锁）；
   - **锁外淘汰析构**：`trim_textures()`、`trim_for_renderer()`、`clear()`、`set_texture_cache_budget()` 与 `get_or_load_asset_texture()` 均在加锁前于栈上声明 `std::vector<core::FrameRef> evicted_frames`，锁内仅将淘汰的 `FrameRef` 移出缓存表，待全部锁退出作用域后再统一析构 `FrameRef`（避免 `FrameBufferPool::release()` 或 GPU 资源释放回调在持锁态下重入）。
3. **`IosAudioOutput` `ObserverGate` 与 `IosVideoSurface` `weak_ptr` 通知观察者安全**（[`src/yacut/platform/ios/ios_audio_output.mm`](../src/yacut/platform/ios/ios_audio_output.mm)、[`src/yacut/platform/ios/ios_video_surface.mm`](../src/yacut/platform/ios/ios_video_surface.mm)）：
   - **`IosAudioOutput::Impl::ObserverGate`**：以 `std::shared_ptr<ObserverGate>`（含 `std::mutex mutex` 与 `Impl* owner`）保护 `AVAudioSessionInterruptionNotification`、`AVAudioSessionRouteChangeNotification` 与 `AVAudioSessionMediaServicesWereResetNotification` 三个异步 block；通知回调持 `gate->mutex` 校验 `owner != nullptr` 后再调用 `handle_*` 获取 `lifecycle_mutex_`（固定锁序 `gate->mutex → lifecycle_mutex_`）；`close()` 必须先在 `lifecycle_mutex_` 之外执行 `remove_session_observers()`（持 `gate->mutex` 将 `owner = nullptr` 并向 `NSNotificationCenter` 注销全部 observer），确保所有在途通知排空且后续通知立即短路，随后才持 `lifecycle_mutex_` 停机并 `AudioQueueDispose`，彻底杜绝异步通知 UAF 与锁序反转；
   - **`IosVideoSurface` `weak_ptr` 观察者与提交门控**：`IosVideoSurface` 以 `std::shared_ptr<Impl>` 持有状态，`UIApplicationDidEnterBackgroundNotification` / `WillEnterForegroundNotification` / `DidBecomeActiveNotification` 三个观察者 block 均按值捕获 `std::weak_ptr<Impl>`，触发时经 `weak_impl.lock()` 保活当次执行；`submit_mutex` 与 `state_mutex` 严格保持 `submit_mutex → state_mutex` 单向锁序，保证 `set_backgrounded(true)`、`replace_layer()`、`detach_renderer()` 与 `~IosVideoSurface()` 返回后零新 Metal 提交且零悬空引用。
4. **`YACutExporter::pause_and_checkpoint()` 工作线程收束（`join_worker`）与资源拆除序**（[`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)）：
   - `pause_and_checkpoint()` 在 `mutex_` 内校验 `active_ && snapshot_.state == ExportState::running` 并通过 `worker_id_ == std::this_thread::get_id()` 拦截进度回调内自调死锁，置位 `pause_requested_` / `stop_requested_` 后释放锁调用 `join_worker()`；
   - `join_worker()` 使用 `joining_` 标志与 `worker_cv_` 串行化并发等待者（仅首位等待者将 `worker_` 移出到局部变量 `to_join` 并在锁外 `join()`，其余调用者等待 `!joining_`），并由局部 RAII `JoinGuard` 在退出时持锁复位 `worker_id_`、`joining_ = false` 并 `notify_all()`；
   - 导出线程响应暂停时先等待已入槽在途视频 Token（<= 4）自然归零（不破坏保序），随后按严格拆除序 `video_encoder->flush()` → `audio_sink_guard.detach()` / `video().detach_sink()` → `muxer.write_trailer()` → `muxer.close()` → `video_encoder.reset()` / `audio_encoder.reset()` → 写入 `paused_checkpoint_` 结束线程，保证 `pause_and_checkpoint()` 返回时全部硬编会话与文件句柄 100% 释放，可立即安全衔接 `YACutEditor::suspend(SuspendLevel::deep)` 或 `deactivate()`。
5. **iOS `PreviewEngine` 后台导出 `beginBackgroundTask` / `endBackgroundTask` 拆除护栏**（[`apps/ios_preview/Sources/PreviewEngine.swift`](../apps/ios_preview/Sources/PreviewEngine.swift)）：
   - `beginExportBackgroundTask()` 切主线程执行并在申请前后两次加 `lock` 复核 `isExportingFlag && backgrounded`：若期间已切回前台或导出已结束，则立即调用 `UIApplication.shared.endBackgroundTask(taskID)` 防止泄漏后台任务配额；若系统拒绝分配（`taskID == .invalid`），立即在 `checkpointQueue` 触发 `pauseExportAndSuspendDeep()`；
   - `pauseExportAndSuspendDeep()` 以 `lock` 保护的 `isCheckpointingFlag` 实现单次重入互斥，并通过 `defer { endExportBackgroundTask() }` 兜底释放后台任务句柄；`endExportBackgroundTask()` 在 `lock` 内原子取出并置 `backgroundTaskID = .invalid` 实现幂等，随后切主线程调用 `UIApplication.shared.endBackgroundTask`；
   - 导出任务线程在 `ExportState::paused` 结束分支加 `lock` 读取 `isCheckpointingFlag`：当且仅当 `!checkpointing` 时主动调用 `endExportBackgroundTask()`；若本次暂停正由 `pauseExportAndSuspendDeep()` 驱动，则把后台任务结束权留给其 `defer`，杜绝 iOS 提前收回后台窗口导致断点 JSON 尚未落盘或 `suspend(with: .deep)` 未完成即被系统挂起。
