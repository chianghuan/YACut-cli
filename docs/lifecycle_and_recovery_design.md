# YACut 跨平台 Surface 与硬件资源回收、重建与恢复设计

> **状态**：Phase 1–4 均已实施并验证通过（含 Phase 4 Android 8.0+ 原生后端、`:yacut-sdk` Kotlin/JNI AAR 与 `:app` Jetpack Compose 预览 App）
> **基线**：`master`（当前实现基线 `eafb963`，设计基线 `8319f35`）
> **目标**：在不破坏 YACut 既有架构美学（`YACutEditor` 单一领域主体、三大终身稳定控制面、无 OS 依赖的纯 HAL、零分配错误路径、`InFlightGuard` 确定性排空）的前提下，系统性补齐 **锁屏、休眠、退后台、视图重建、低内存回收、设备热插拔与 GPU 重置** 等全平台场景下的状态保持与无缝恢复能力，并补全 **后台导出暂停 / 回前台断点续导** 能力。
> **关联文档**：[export.md](export.md)、[lifetime_and_pointer_audit.md](lifetime_and_pointer_audit.md)、[audio_video_pipeline.md](audio_video_pipeline.md)、[apple_metal_design.md](apple_metal_design.md)、[vulkan_design.md](vulkan_design.md)、[proj/Android/README.md](../proj/Android/README.md)

---

## 1. 问题背景与核心约束

在桌面短时预览和 CLI 离线导出场景下，GPU 上下文、硬解码器、音频输出与呈现 Surface 通常从启动存活到退出；但在真实生产环境（尤其是 **iOS / Android 移动端** 与 **桌面长驻编辑器**）中，操作系统随时可能单方面回收或重置底层硬件资源：

1. **移动端退后台 / 锁屏 / 切页**：
   - **iOS**：退后台后禁止提交 Metal GPU 命令（违者触发系统 `SIGKILL`）；锁屏或久置退后台时系统会主动销毁 `VTDecompressionSession` / `VTCompressionSession`（唤醒后返回 `kVTInvalidSessionErr = -12903`）；`mediaserverd` 重启时发出 `AVAudioSessionMediaServicesWereResetNotification` 令整个 `AudioQueue` 失效；低内存触发 `didReceiveMemoryWarning`。
   - **Android**：切后台、锁屏或路由跳页时 `SurfaceView` 必然触发 `surfaceDestroyed`（`ANativeWindow` 立即作废），回前台才通过 `surfaceCreated` 下发全新的 `ANativeWindow`；低内存或后台抢占会回收 `AMediaCodec`（抛 `CodecException`）；切耳机/蓝牙使 `AAudio` 流断开（`AAUDIO_ERROR_DISCONNECTED`）。
2. **桌面端休眠 / 锁屏 / 显示器与声卡热插拔 / 显卡 TDR**：
   - **Windows**：锁屏、RDP 切换、显示器休眠或显卡驱动重置（TDR）会触发 `VK_ERROR_SURFACE_LOST_KHR` / `VK_ERROR_DEVICE_LOST`；插拔 USB 耳机、切换默认播放设备或休眠唤醒会令 `WASAPI` 返回 `AUDCLNT_E_DEVICE_INVALIDATED`。
   - **macOS**：合盖休眠、拔外接屏或双卡/eGPU 切换会影响 `CAMetalLayer` 的 `MTLDevice` 与 EDR Headroom；休眠久置同样可能遇到 `kVTInvalidSessionErr`；默认音频设备切换影响 `CoreAudio` 延迟与路由。
   - **Linux**：系统休眠唤醒使 `ALSA` 返回 `-ESTRPIPE` / `-ENODEV`；Wayland/X11 Surface 销毁重建触发 `VK_ERROR_SURFACE_LOST_KHR`。

### 架构审美护栏（不可破坏的既有不变量）

1. **绝不引入“上帝 LifecycleManager”**：所有恢复能力必须作为既有 `YACutEditor` 形态机与各层后端的正交延伸，避免双轨状态机。
2. **HAL 与 Core 零 OS 依赖**：`src/yacut/core/` 与 `src/yacut/hal/` 不得引入任何 UIKit / Android NDK / Win32 / Metal / Vulkan 头文件。
3. **复用既有排空与书签基础设施**：`YACutEditor` 已经具备 `detach_target()`、`release_resources()`、`retarget_to_player()`、`preview_bookmark_playhead_` 与 `OrphanedSession` 收尸机制，新能力必须复用而非另起炉灶。
4. **控制面终身稳定契约不变**：跨挂起、换 Surface、深释放与恢复后，`editor.player()`、`editor.exporter()`、`editor.grabber()` 引用地址永不改变、永不悬空。

---

## 2. 当前代码库全平台恢复能力审计

逐文件核查当前 `master`（`eafb963`）各平台后端、编辑器核心与导出层的真实落地现状（Phase 1–4 均已落地）：

| 平台 / 层级 | Surface / Swapchain | GPU Context / 纹理池 | 硬解 / 硬编 | 音频输出 | 当前实现状态与剩余边界 |
| --- | --- | --- | --- | --- | --- |
| **iOS** | [ios_video_surface.mm](../src/yacut/platform/ios/ios_video_surface.mm)：退后台阻断提交（`set_backgrounded` + `weak_ptr` 前后台监听）；已实现 `replace_layer()` / `detach_layer()` 热替换 `CAMetalLayer`；无 layer 返回 `ErrorCode::surface_lost`；回前台自动刷新 EDR Headroom | [metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm) / [metal_renderer.mm](../src/yacut/platform/apple/metal_renderer.mm)：已实现 `IRenderer::trim_caches()`（释放各空闲纹理池 + `CVMetalTextureCacheFlush(cv_cache, 0)` + 清理临时回读与 LUT 缓存） | [videotoolbox_decoder.cpp](../src/yacut/platform/apple/videotoolbox_decoder.cpp) / [videotoolbox_encoder.cpp](../src/yacut/platform/apple/videotoolbox_encoder.cpp)：已识别 `kVTInvalidSessionErr` / `kVTVideoDecoderMalfunctionErr` / `kVTVideoEncoderMalfunctionErr` 并返回 `ErrorCode::session_invalidated`（保留参数集/extradata 便于原地重建） | [ios_audio_output.mm](../src/yacut/platform/ios/ios_audio_output.mm)：已通过 `ObserverGate` 监听 `Interruption`、`RouteChange`（含 `OldDeviceUnavailable` / 采样率变化）与 `AVAudioSessionMediaServicesWereResetNotification`，自动重建 `AVAudioSession` 与 `AudioQueue`（5ms 淡入 + 软膝限幅） | **Phase 1–2 闭环已落地**：`YACutSDK` 与 [PreviewEngine.swift](../apps/ios_preview/Sources/PreviewEngine.swift) 已接入 `suspend`/`resumePlayer`/`replaceSurface`/`trimMemory` 与 `beginBackgroundTask` + `pauseAndCheckpoint()` / `start(from:progressHandler:)`（ObjC `startFromCheckpoint:progressHandler:error:`） |
| **Android**（API 26+，Phase 4 已落地） | [android_video_surface.cpp](../src/yacut/platform/android/android_video_surface.cpp)：优先 `VK_KHR_android_surface` + `VulkanSwapchain` 零回读上屏（支持 Post-ODT 字幕叠层），无 Vulkan 自动回落 `ANativeWindow_lock` / `unlockAndPost`（`WINDOW_FORMAT_RGBA_8888`）；`replace_window()` / `detach_window()` / `set_backgrounded()` 同步持有 `submit_mutex`，保障 `surfaceDestroyed` 返回前零在途提交；无窗口返回 `ErrorCode::surface_lost` | 复用 [vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp) / [vulkan_renderer.cpp](../src/yacut/platform/vulkan/vulkan_renderer.cpp)（`device_lost` 锁存与非阻塞 `trim_caches()`）；`AHardwareBuffer` 外部纹理零拷贝为后续规划 | [mediacodec_video_decoder.cpp](../src/yacut/platform/android/mediacodec_video_decoder.cpp)（H.264/HEVC/VP9/AV1）/ [mediacodec_video_encoder.cpp](../src/yacut/platform/android/mediacodec_video_encoder.cpp)（H.264/HEVC 8-bit）：捕获 `AMEDIACODEC_ERROR_RECLAIMED` / `AMEDIACODEC_ERROR_INSUFFICIENT_RESOURCE` 及运行时致命错误 → 销毁坏会话返回 `ErrorCode::session_invalidated`（解码走 L1 1× 重建 + 纯 LGPL FFmpeg 软解回落） | [aaudio_audio_output.cpp](../src/yacut/platform/android/aaudio_audio_output.cpp)：API 26+ `AAudio` 低延迟共享流（Float32 优先、回退 `PCM_I16`；0.85 软膝限幅 + 5ms 淡入）；`error_callback` 捕获 `AAUDIO_ERROR_DISCONNECTED` 后唤醒独立恢复线程按 `{50, 150, 300}ms` 有界退避重建，全败交由墙钟静音兜底；`start()` 失败原地重建重试 1 次 | **Phase 4 闭环已落地**：`proj/Android/`（`:yacut-sdk` Kotlin/JNI AAR + [PreviewEngine.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/PreviewEngine.kt) / [PerfMetricsOverlay.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/PerfMetricsOverlay.kt)）已接入 `suspend`/`resumePlayer`/`replaceSurface`/`resizeSurface`/`trimMemory`、断点续导（`pending_export_checkpoint.json`）与 `YACutPerfMetric`（`render.*`/`audio.*`）；`AHardwareBuffer` 零拷贝与 `AImageDecoder` 为后续规划 |
| **Windows** | [vulkan_swapchain.cpp](../src/yacut/platform/vulkan/vulkan_swapchain.cpp)：已处理 `OUT_OF_DATE` / `SUBOPTIMAL`、`0×0` 最小化静默跳过、`VK_ERROR_SURFACE_LOST_KHR -> ErrorCode::surface_lost`、`VK_ERROR_DEVICE_LOST -> ErrorCode::device_lost` | [vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp) / [vulkan_renderer.cpp](../src/yacut/platform/vulkan/vulkan_renderer.cpp)：已实现 `mark_device_lost()` / `device_lost()` 锁存与 `trim_caches()`（非阻塞回收已完成上传槽、空闲池、回读与 UBO 缓冲） | `FFmpegD3D11VAVideoDecoder` / `FFmpegHwVideoEncoder`（由会话级重建与软解/软编兜底承接） | [wasapi_audio_output.cpp](../src/yacut/platform/windows/wasapi_audio_output.cpp)：已检测 `AUDCLNT_E_DEVICE_INVALIDATED` / `AUDCLNT_E_SERVICE_NOT_RUNNING`，释放旧 COM 接口并有界退避重试 3 次（50/150/300ms，响应 `stop`/`close` 中断），失败退出活跃态交由墙钟静音兜底 | **Phase 3 已落地**：锁屏、最小化、声卡热插拔与 TDR 均具备 L1/L2/L4 恢复通路 |
| **macOS** | [cocoa_surface.cpp](../src/yacut/platform/macos/cocoa_surface.cpp) / [cocoa_window.mm](../src/yacut/platform/macos/cocoa_window.mm) / [metal_layer_presenter.mm](../src/yacut/platform/apple/metal_layer_presenter.mm)：支持 `layer.device` 同步、`nextDrawable == nil` 静默跳过；已监听 `NSApplicationDidChangeScreenParametersNotification` 及窗口切屏/色彩配置/Backing 属性变更自动刷新 EDR Headroom | 同 iOS（`MetalGpuContext::trim_caches()` + `MetalRenderer::trim_caches()`） | 同 iOS（`VideoToolbox` 解码/编码均已处理 `session_invalidated`） | [coreaudio_output.cpp](../src/yacut/platform/macos/coreaudio_output.cpp)：已监听 `kAudioHardwarePropertyDefaultOutputDevice` 动态刷新硬件延迟；`AudioQueueStart` 失败时原地重建队列重试一次 | **Phase 1 & 3 已落地**：休眠唤醒、切屏 EDR 与切声卡全闭环 |
| **Linux** | 同 Vulkan（已支持 `0×0` 静默跳过、`VK_ERROR_SURFACE_LOST_KHR -> surface_lost`、`VK_ERROR_DEVICE_LOST -> device_lost`） | 同 Vulkan（`device_lost` 锁存与 `trim_caches()`） | VA-API / V4L2 M2M / 软解 | [alsa_audio_output.cpp](../src/yacut/platform/linux/alsa_audio_output.cpp)：已处理 `-EINTR`、`-EPIPE`（`snd_pcm_prepare`）、`-ESTRPIPE`（轮询 `snd_pcm_resume` 上限 50 次并回落 `snd_pcm_prepare`）与 `-ENODEV`/`-EBADFD`（有界退避重开 3 次 50/150/300ms） | **Phase 3 已落地**：休眠恢复、欠载与声卡移除不卡死主时钟 |
| **Editor 核心** | `detach_target()` 保留热管线与 `preview_bookmark_playhead_`；已实现 `replace_surface()`、`suspend(light/deep)`、`resume_player()`、`trim_memory()`、`set_runtime_event_callback()` | `release_resources()` 完整释放 `shared_pipeline_` 与 `renderer_`；`RuntimeEventHub::device_lost_pending` 驱动 L4 全栈重建；`trim_memory()` 同步裁剪 `EffectGpuCache` 与 `IRenderer::trim_caches()` | [clip_decode_session.cpp](../src/yacut/editor/clip_decode_session.cpp)：`RealClipDecodeSession` 已落地 L1 `session_invalidated` 自愈（1× 硬件原地重建 + FFmpeg 软解回落 + 关键帧补解） | [playback_clock.cpp](../src/yacut/core/runtime/playback_clock.cpp) + [player_audio.cpp](../src/yacut/editor/player_audio.cpp)：已支持运行中音频断流无缝墙钟降级（`audio_fallback_silent`）与回调恢复后 C⁰ 平滑重锚（`audio_recovered`） | **Phase 1–4 核心闭环完备** |
| **Export 导出** | 无 Surface 依赖；支持 `ExportState::paused` 停靠断点并彻底释放编解码与封装句柄 | 暂停封口即释放全部导出缓冲池与硬件编码会话 | 续导分段强制 `closed_gop = true`；无打断单段走零拷贝/零 Remux 快路径 | 续导路径使用无损管线原生 f32 `audio.pcm` 暂存，最终合并阶段单次连续编码（零 AAC priming 缝），支持 2-Pass `measured_lufs` 缓存 | **Phase 2 已落地**：[export_checkpoint.cpp](../src/yacut/editor/export_checkpoint.cpp) `yacut-export-checkpoint-v2` 整份草稿+文件元数据指纹校验与崩溃残留 `audio.pcm` 截断幂等恢复 |

---

## 3. 总体架构：四级渐进恢复模型

为避免把“轻量瞬态抖动”和“致命设备重置”混为一谈，系统将恢复能力划分为 **L1 → L4 四个正交层级**。原则是：**能由底层无感自愈的绝不惊动上层；必须宿主协作的提供极简、统一的跨平台原语**。

```mermaid
flowchart TD
    E["运行时故障 / 系统生命周期事件"] --> L1{"L1 后端可静默自愈?"}
    L1 -- "VT InvalidSession / WASAPI 切设备 / ALSA ESTRPIPE / Swapchain OUT_OF_DATE" --> R1["后端内部重建会话 / 关键帧补解 / 重开音频流\n对上层与用户 0 感知"]
    L1 -- "Surface 销毁或重建 (Android surfaceDestroyed / 视图重建 / VK_SURFACE_LOST)" --> L2["L2 Surface 热摘除与热替换\n保留热管线 + 播头/播放态意图，换新 Surface 后首帧即显"]
    L1 -- "退后台 / 锁屏 / 内存告警 (MemoryWarning / TrimMemory)" --> L3["L3 分级挂起与恢复\nLight: 停泵 + 停音频 + 清瞬态缓存\nDeep: release_resources 保留草稿/参数/书签"]
    L1 -- "GPU Device Lost (VK_ERROR_DEVICE_LOST / eGPU 移除)" --> L4["L4 全栈重建\n销毁 Renderer + Pipeline，通知宿主重绑 Surface 并按书签恢复"]
```

---

## 4. 关键机制详细设计

### 4.1 最小化的错误码分层（保持零分配错误契约）

在 [`src/yacut/core/error.hpp`](../src/yacut/core/error.hpp) 的对应分段中已新增 **3 个可恢复环境错误码**（与 `error_message()` 常量字符串表完全对齐），将“可自愈的环境失效”与“不可恢复的素材/逻辑错误”彻底解耦：

| 分段 | `ErrorCode`（枚举值） | `error_message()` | 语义与触发源 | 上层实际动作 |
| --- | --- | --- | --- | --- |
| 编解码（100–199） | `session_invalidated = 104` | `"codec session invalidated"` | 硬件编解码会话被 OS 回收（Apple `kVTInvalidSessionErr` / `kVTVideoDecoderMalfunctionErr` / `kVTVideoEncoderMalfunctionErr`、Android `AMediaCodec` `AMEDIACODEC_ERROR_RECLAIMED` / `AMEDIACODEC_ERROR_INSUFFICIENT_RESOURCE` 等运行时失效） | `RealClipDecodeSession` 触发 L1 原地重建与关键帧补解（失败回退 FFmpeg 软解）；导出侧 `VideoToolboxVideoEncoder::session_invalidated()` 与 `MediaCodecVideoEncoder::session_invalidated()` 置位并交由上层错误处理/断点保护 |
| 渲染（200–299） | `surface_lost = 201` | `"render surface lost"` | 呈现表面失效（`VK_ERROR_SURFACE_LOST_KHR`、iOS `IosVideoSurface` 无有效 `CAMetalLayer`、Android `AndroidVideoSurface` 无有效 `ANativeWindow` 或 `ANativeWindow_lock` / `unlockAndPost` 失败） | `YACutPlayer` 暂停上屏、置 `paused_by_runtime_error_` 并发出 `RuntimeEventKind::surface_lost`，宿主调用 L2 `replace_surface()` |
| 渲染（200–299） | `device_lost = 202` | `"gpu device lost"` | GPU 设备整体丢失（`VK_ERROR_DEVICE_LOST`、Metal 设备移除） | `YACutPlayer` 暂停上屏并发出 `RuntimeEventKind::device_lost`；`YACutEditor::RuntimeEventHub` 置 `device_lost_pending`，下次 `resume_player()` 自动触发 L4 `release_resources()` 全栈重建 |

> **审美说明**：不引入复杂异常体系或动态错误对象，完全延续 `ErrorCode` 轻量枚举 + `error_message()` 常量字符串表的设计。

---

### 4.2 L1 后端静默自愈与 `IRenderer::trim_caches()`

#### A. 硬编解码会话失效自愈（VideoToolbox / Android AMediaCodec）
- **Apple 解码器层**（`VideoToolboxDecoder`，[`videotoolbox_decoder.cpp`](../src/yacut/platform/apple/videotoolbox_decoder.cpp)）：
  - 通过 `is_vt_decoder_session_invalidated(OSStatus)` 显式识别 `kVTInvalidSessionErr`（`-12903`）与 `kVTVideoDecoderMalfunctionErr`（`-12911`）。
  - 捕获后标记 `session_invalidated_ = true`、调用 `teardown_broken_session()` 销毁坏会话，并在 `submit()` / `retrieve()` 返回 `ErrorCode::session_invalidated`（同时保留 `preserved_parameter_sets_` 与 extradata，便于 `configure()` 原地重建）。
- **Apple 编码器层**（`VideoToolboxVideoEncoder`，[`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp)）：
  - 通过 `is_vt_encoder_session_invalidated(OSStatus)` 识别 `kVTInvalidSessionErr` 与 `kVTVideoEncoderMalfunctionErr`，暴露 `session_invalidated()` 查询并在 `teardown_broken_session()` 中保留 `config_`、`parameter_sets_` 与 `raw_extradata_`。
- **Android `AMediaCodec` 解码 / 编码层**（`MediaCodecVideoDecoder`，[`mediacodec_video_decoder.cpp`](../src/yacut/platform/android/mediacodec_video_decoder.cpp) & `MediaCodecVideoEncoder`，[`mediacodec_video_encoder.cpp`](../src/yacut/platform/android/mediacodec_video_encoder.cpp)）：
  - 解码侧通过 `is_session_invalidated_status(media_status_t)` 识别 `AMEDIACODEC_ERROR_RECLAIMED`、`AMEDIACODEC_ERROR_INSUFFICIENT_RESOURCE`、`AMEDIA_ERROR_UNKNOWN`、`AMEDIA_ERROR_INVALID_OBJECT` 与 `AMEDIA_ERROR_INVALID_OPERATION`（以及启动后其它致命错误），原子置位 `session_invalidated_`、调用 `teardown_broken_session()` 销毁损坏实例并在 `submit_packet()` / `retrieve()` / `signal_end_of_stream()` / `flush()` 返回 `ErrorCode::session_invalidated`；
  - 编码侧在运行期 `dequeue`/`queue`/输出排空遇到致命错误时通过 `fail_runtime_codec()` 置位 `session_invalidated_`、调用 `teardown_broken_session()` 释放坏编码器并返回 `ErrorCode::session_invalidated`，暴露 `session_invalidated()` 供导出控制面查询。
- **会话协调层**（`RealClipDecodeSession`，[`clip_decode_session.cpp`](../src/yacut/editor/clip_decode_session.cpp)）：
  - 通过内部 `SessionDecodeObserver` + `SessionObservingDecoder` 拦截 `ErrorCode::session_invalidated`，在 `decode()` 失败且观测到会话失效时自动进入 `recover_after_session_invalidated()`（每个解码请求最多自愈 1 次，由 `active_epoch_ops_` / `RecoveryOpGuard` 纳入关闭排空保护）：
    1. **1× 硬件原地重建**：对当前 `active_decoder_` 重新 `configure(build_decoder_config())`，清空预读器并排空 `io_exec_`（`reset_demux()`），重建 `ClipDecoder`（`require_keyframe_after_flush = true`）从目标 `source_ts` 之前最近关键帧静默补解直至对齐目标帧；
    2. **FFmpeg 软解保底**：若硬件重建或二次解码仍失败，切换为 `ffmpeg::FFmpegSoftVideoDecoder`，清空 `decoder_backend_`，再次 `reset_demux()` 从最近关键帧补解对齐目标 `source_ts`，并同步更新帧元信息与 `SourceProbeCache`。

#### B. 音频输出断连自愈（全平台统一语义）
- **不阻塞主时钟铁律**：音频硬件故障时，先在后端内部尝试无感重开设备；若当前无可用输出设备（如拔掉唯一声卡），则退出活跃流并由 `PlaybackClock`（`audio_stall_threshold = 150ms`）与 `YACutPlayer::Impl::check_audio_clock_fallback()` **平滑切换回 C⁰ 连续墙钟静音模式**（发出 `RuntimeEventKind::audio_fallback_silent`）；硬件回调恢复拉流后以当前播头平滑重锚回 `audio_master` 并发出 `RuntimeEventKind::audio_recovered`。
- 各平台实际实现：
  - **iOS（`IosAudioOutput`，[`ios_audio_output.mm`](../src/yacut/platform/ios/ios_audio_output.mm)）**：经 `ObserverGate` 监听 `AVAudioSessionInterruptionNotification`、`AVAudioSessionRouteChangeNotification`（处理 `OldDeviceUnavailable` 与采样率变更）与 `AVAudioSessionMediaServicesWereResetNotification` → `rebuild_and_restart_locked()` 销毁旧 `AudioQueue`、重新配置 `AVAudioSession` 并以 5ms 淡入重建重启；`start()` 失败时亦原地重建重试 1 次。
  - **Android（`AAudioOutput`，[`aaudio_audio_output.cpp`](../src/yacut/platform/android/aaudio_audio_output.cpp)）**：API 26+ 共享模式优先 `AAUDIO_FORMAT_PCM_FLOAT` + `LOW_LATENCY`（逐级降级至 `NONE` / `PCM_I16`），设 `2×burst` 缓冲并内置 0.85 软膝限幅与 5ms 淡入；`error_callback` 捕获 `AAUDIO_ERROR_DISCONNECTED` 后唤醒独立恢复线程（严禁在 AAudio 回调内 `AAudioStream_close`）按 `{50, 150, 300}ms` 有界退避重试 3 次重建并带 5ms 淡入重启（可被 `stop()`/`close()` 立即中断），全败后释放流交由墙钟静音兜底；`start()` 遇到 `AAudioStream_requestStart` 失败时亦原地重建重试 1 次。
  - **Windows（`DesktopAudioOutput` / WASAPI，[`wasapi_audio_output.cpp`](../src/yacut/platform/windows/wasapi_audio_output.cpp)）**：检测 `AUDCLNT_E_DEVICE_INVALIDATED` / `AUDCLNT_E_SERVICE_NOT_RUNNING` → 彻底释放旧 COM 接口并按 `{50, 150, 300}ms` 有界退避重试 3 次重枚举默认端点（期间响应 `stop`/`close` 立即中断），全部失败或连续 5 次错误后退出活跃态交由墙钟静音降级。
  - **macOS（`DesktopAudioOutput` / CoreAudio，[`coreaudio_output.cpp`](../src/yacut/platform/macos/coreaudio_output.cpp)）**：监听 `kAudioHardwarePropertyDefaultOutputDevice` 变更实时刷新硬件延迟；`AudioQueueStart` 失败时原地重建队列重试 1 次。
  - **Linux（`LinuxAlsaAudioOutput`，[`alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp)）**：写循环显式处理 `-EINTR`、`-EPIPE`（`snd_pcm_prepare`）、`-ESTRPIPE`（系统休眠恢复：最多 50 次 × 10ms 轮询 `snd_pcm_resume`，失败回落 `snd_pcm_prepare`）与 `-ENODEV` / `-EBADFD`（关闭句柄并按 `{50, 150, 300}ms` 有界退避重开 3 次，失败退出音频线程交由墙钟静音降级）。

#### C. Swapchain / Drawable 瞬态容错与 `IRenderer::trim_caches()`
- **HAL 统一裁剪接口**（[`src/yacut/hal/renderer.hpp`](../src/yacut/hal/renderer.hpp)）：`hal::IRenderer` 新增虚方法 `virtual void trim_caches() noexcept {}`（清理空闲瞬态纹理池与外部纹理缓存，绝不破坏在途帧引用与已加载着色器管线）。
- **Vulkan（[`vulkan_swapchain.cpp`](../src/yacut/platform/vulkan/vulkan_swapchain.cpp) & [`vulkan_gpu_context.cpp`](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp) & [`vulkan_renderer.cpp`](../src/yacut/platform/vulkan/vulkan_renderer.cpp) & Android [`android_video_surface.cpp`](../src/yacut/platform/android/android_video_surface.cpp)）**：
  - 窗口最小化或尺寸为 `0×0` 时直接静默跳过提交返回 `ok`（不报错、不销毁管线）；
  - `VK_ERROR_SURFACE_LOST_KHR` 映射为 `ErrorCode::surface_lost`；`VK_ERROR_DEVICE_LOST` 调用 `owner_ctx->mark_device_lost()` 并映射为 `ErrorCode::device_lost`；Android `AndroidVideoSurface` 通过 `attach_renderer()` 共享同一套 `VulkanGpuContext` + `VulkanSwapchain`（`VK_KHR_android_surface`），无窗口或退后台由 `submit_mutex` 同步排空后阻断提交；
  - `VulkanRenderer::trim_caches()` 清理空闲 `CommandSlot` UBO 缓冲并委托 `VulkanGpuContext::trim_caches()`（非阻塞回收已完成上传槽、清空各 `FrameBufferPool` 空闲槽及回读缓冲）。
- **Apple Metal（[`metal_layer_presenter.mm`](../src/yacut/platform/apple/metal_layer_presenter.mm) & [`metal_gpu_context.mm`](../src/yacut/platform/apple/metal_gpu_context.mm) & [`metal_renderer.mm`](../src/yacut/platform/apple/metal_renderer.mm)）**：
  - `[layer nextDrawable]` 返回 `nil` 或 `drawableSize <= 0` 时静默跳过当前帧，不作为 `render_failed` 终止播放器；
  - `MetalRenderer::trim_caches()` 调用 `MetalGpuContext::trim_caches()`（`clear_retained()` 各纹理/上传/导出/导入池 + `CVMetalTextureCacheFlush(cv_cache, 0)` + 释放临时回读与字幕上传缓冲）并清空渲染器 `lut3d_cache`。
  - `EditorPipeline::trim_caches()` 在调用 `observing_renderer_->trim_caches()` 之前先执行 `EffectGpuCache::trim_for_renderer()`，释放 `.yafx` 静态素材纹理 LRU 缓存而不卸载已编译着色器程序。

---

### 4.3 L2 & L3：统一生命周期原语（`YACutEditor` 已落地扩展）

不破坏 `YACutEditor` 现有的 `attach_*` / `retarget_to_*` / `detach_target` / `release_resources` 语义，已在 [`src/yacut/editor/editor.hpp`](../src/yacut/editor/editor.hpp) 与 [`src/yacut/editor/player.hpp`](../src/yacut/editor/player.hpp) 上落地以下正交生命周期原语：

```cpp
namespace yacut::editor {

// 定义于 src/yacut/editor/editor.hpp
enum class SuspendLevel : std::uint8_t {
  // 轻挂起（短时锁屏 / 切后台 / 页面暂离）：
  // 停播放泵、停音频输出、解绑 Surface、清理瞬态 GPU 缓存池；保留热 Reader/Decoder，回前台毫秒级恢复。
  light = 0,
  // 深挂起（长时退后台 / MemoryWarning / TrimMemory）：
  // 记录 playhead 与播放意图，彻底释放全部 Reader/Decoder/GPU 渲染器与纹理池（复用 release_resources()），
  // 仅保留轻量的 DraftDocument、EffectParams 与恢复书签，内存降至最低防系统强杀。
  deep,
};

// 定义于 src/yacut/editor/player.hpp
enum class RuntimeEventKind : std::uint8_t {
  surface_lost = 0,       // 需宿主提供新 Surface 调用 replace_surface / resume_player
  device_lost,            // GPU 设备丢失，引擎已或需重建渲染管线
  audio_fallback_silent,  // 音频设备不可用已平滑降级为墙钟静音
  audio_recovered,        // 音频设备重连成功
  export_suspended,       // 导出已安全停靠在断点（可回前台续导）
};

struct RuntimeEvent {
  RuntimeEventKind kind = RuntimeEventKind::surface_lost;
  core::Status status{};
};

using RuntimeEventCallback = std::function<void(const RuntimeEvent&)>;

// YACutEditor 公开成员（src/yacut/editor/editor.hpp）
// 1. 轻/深挂起：自动记录当前形态、playhead 书签与 was_playing 意图；幂等可重入。
core::Status suspend(SuspendLevel level = SuspendLevel::light);

// 2. 恢复预览：可传入原 Surface 或重建后的新 Surface（与可选新 AudioOutput / PlayerConfig）；
//    若收到过 device_lost 则自动先执行 L4 release_resources() 重建缺失管线/渲染器，
//    seek 到挂起前书签刷新首帧，并按 resume_playback_if_was_playing 恢复播放。
core::Status resume_player(const std::shared_ptr<hal::VideoSurface>& surface,
                           std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                           PlayerConfig config = {},
                           bool resume_playback_if_was_playing = true);

// 3. 热替换 Surface（适用于 surfaceDestroyed/surfaceCreated、视图树重建、VK_SURFACE_LOST 等）：
//    若当前在播放中，自动停泵→解绑旧 Surface→绑定新 Surface→首帧同步刷新→无缝恢复播放；
//    传 nullptr 表示仅安全摘除已失效的 Surface（进入轻挂起无 Surface 态），等待新 Surface 到来。
core::Status replace_surface(const std::shared_ptr<hal::VideoSurface>& new_surface);

// 4. 仅释放瞬态缓存（响应轻度内存告警，不中断当前附着态；同时裁剪 EffectGpuCache 与 IRenderer::trim_caches()）。
void trim_memory() noexcept;

// 5. 注册运行时生命周期/故障事件回调（经 RuntimeEventHub 锁外触发；禁止在回调内同步反调 Editor/Player）。
void set_runtime_event_callback(RuntimeEventCallback callback);

}  // namespace yacut::editor
```

#### 状态流转图（复用既有 `EditorTarget`，不增设冗余状态机）

```mermaid
stateDiagram-v2
    [*] --> Idle: create() + load()
    Idle --> Player: attach_surface()
    Player --> Player: replace_surface(new_surf)\n[换层 + 恢复书签 + 保持播放态]
    Player --> SuspendedLight: suspend(light) / replace_surface(nullptr)\n[保留热管线 + 记书签/was_playing + trim_memory]
    Player --> SuspendedDeep: suspend(deep)\n[release_resources + 记书签/was_playing]
    SuspendedLight --> SuspendedDeep: suspend(deep) [收到 MemoryWarning]
    SuspendedLight --> Player: resume_player(surf) / replace_surface(new_surf)
    SuspendedDeep --> Player: resume_player(surf)\n[自动重建 Renderer & Pipeline + seek(bookmark)]
```

#### 为什么这套设计不破坏原架构审美？
- `suspend(light)` 内部**直接复用 `detach_target()`**（额外调用 `trim_memory()` 并记录 `was_playing_before_suspend_`）；
- `suspend(deep)` 内部**直接复用 `release_resources()`**（保留 `preview_bookmark_playhead_` 与 `was_playing_before_suspend_`）；
- `resume_player()` 若检测到 `runtime_events_->device_lost_pending` 则自动先走 `release_resources()` 完成 L4 全栈重建，否则复用 `attach_player_impl(..., restore_bookmark=true)`，并在 `was_playing_before_suspend_ && resume_playback_if_was_playing` 时调用 `player_->play()`；
- `replace_surface(nullptr)` 直接委托 `suspend(SuspendLevel::light)`，`replace_surface(new_surf)` 直接委托 `resume_player(new_surf, nullptr, PlayerConfig{}, true)`（自动沿用 `last_audio_output_` 与 `last_player_config_`）；
- **所有复杂排空、超时收尸（`OrphanedSession`）、书签恢复全部 100% 走原有单一路径，零重复逻辑**。

---

### 4.4 后台导出暂停与回前台断点续导（Segment-Checkpoint Export 已实现）

这是移动端（尤其 iOS / Android）视频剪辑导出最关键的生产能力：用户导出一条 3 分钟 4K 视频，中途回微信或锁屏，**绝不能让已经导了 80% 的进度直接作废重来**。该能力已在 [`export_checkpoint.hpp`](../src/yacut/editor/export_checkpoint.hpp) / [`export_checkpoint.cpp`](../src/yacut/editor/export_checkpoint.cpp)、[`export_remux.hpp`](../src/yacut/editor/export_remux.hpp) / [`export_remux.cpp`](../src/yacut/editor/export_remux.cpp) 与 [`exporter.hpp`](../src/yacut/editor/exporter.hpp) / [`exporter.cpp`](../src/yacut/editor/exporter.cpp) 完整实现。

#### 为什么“仅暂停线程、保活编码器与 Muxer”在移动端行不通？
1. **iOS 后台约 30 秒强制挂起进程**，锁屏后系统会回收 `VTCompressionSession`，回前台原会话直接报 `kVTInvalidSessionErr`；
2. 进程在后台随时可能被 Jetsam / Android LMK 杀掉，若只存在内存中，进度全部丢失；
3. MP4 容器未 `write_trailer()` 前的半成品 `.part` 文件缺少 `moov` 原子，无法直接继续往后追加帧。

#### 已实现架构：GOP 边界分段封口 + 零重编 Remux 断点续导（Segment-Checkpoint Export）

利用 YACut 现有的 `ExportConfig::{export_in, export_out}`、`.part` 暂存与原子替换机制以及 `MediaStreamReader` / `ffmpeg::Muxer`（底层 `libavformat`）封装能力，实现零画质损失的断点续导模型：

```mermaid
flowchart LR
    S0["开始导出 [in, out)"] --> W0["单段快路径写 .part\n实时推进 committed_frames"]
    W0 -- "正常完成" --> F0["单段直接 atomic_replace_file\n零额外拷贝 / 零 Remux!"]
    W0 -- "退后台 / pause_and_checkpoint()" --> P0["排空在途 <=4 帧并 flush 编码器\n写 trailer 封口 seg_000\n返回 ExportCheckpoint (ExportState::paused)\n立即释放 Encoder/Muxer"]
    P0 -- "回前台 start_from_checkpoint(cp)" --> W1["校验 yacut-export-checkpoint-v2 指纹\n截断崩溃残留 audio.pcm\n续写 seg_001 + 无损 f32 audio.pcm"]
    W1 -- "再次退后台" --> P1["封口 seg_001 + 刷盘 audio.pcm\n追加至 checkpoint.segment_paths"]
    W1 -- "全部分段完成" --> M["remux_export_segments() 包级零重编 Remux\n+ ContinuousPcmAudioEncoder 单次连续编码\n+ fast_start + atomic_replace_file\n清理 staging_dir"]
```

#### 核心实现细节与零瑕疵保证

1. **零重编、零额外开销（正常路径 0 成本）**：
   - 未被打断的导出走单段直出路径（`run_muxed_export` / `run_wav_export`），直接复用 `atomic_replace_file` 原子重命名，**与断点功能引入前性能完全一致**；
   - 发生过断点暂停的导出，最终合并阶段通过 `detail::remux_export_segments()`（[`export_remux.cpp`](../src/yacut/editor/export_remux.cpp)）执行 Packet-Level Stream Copy（不解码、不重编码视频），并计算跨段 `global_min_slack_ticks` 保证含 B 帧重排时全局 DTS 严格单调连续。
2. **断点数据结构与序列化（[`export_checkpoint.hpp`](../src/yacut/editor/export_checkpoint.hpp)）**：
   ```cpp
   enum class ExportState : std::uint8_t {
     idle = 0, running, completed, cancelled, failed, paused,
   };

   struct YACUT_API ExportCheckpoint {
     static constexpr std::uint32_t kCurrentSchemaVersion = 1;

     std::uint32_t schema_version = kCurrentSchemaVersion;
     std::string output_path;
     std::string staging_dir;                   // 同目录隐藏暂存目录 .<filename>.yacut_resume
     std::string draft_fingerprint;             // yacut-export-checkpoint-v2 SHA-256 十六进制指纹
     ExportCheckpointConfig config{};           // 容器/视频/音频/响度关键参数快照
     std::uint64_t next_video_frame_index = 0;  // 下一待编码视频帧序号（按 RationalFps 精确还原 PTS）
     std::uint64_t total_video_frames = 0;      // 总视频帧数
     std::int64_t next_audio_sample = 0;        // 下一待编码音频采样序号（精确到样本，无漂移）
     std::uint64_t audio_pcm_frames = 0;        // audio.pcm 已提交的管线原生 f32 帧数
     std::optional<double> measured_lufs;       // 两遍响度归一 Pass 1 综合响度缓存（静音序列化为 "-inf"）
     std::vector<std::string> segment_paths;    // 已封口视频分段路径（seg_000.*, seg_001.*...）
     std::vector<std::uint64_t> segment_frame_counts;  // 每分段已提交帧数（总和 == next_video_frame_index）
     std::string audio_pcm_path;                // 无损管线原生 f32 交错暂存音频（staging_dir/audio.pcm）
     std::chrono::nanoseconds export_in{0};
     std::chrono::nanoseconds export_out{0};

     bool valid() const noexcept;
     std::string to_json() const;
     static core::Expected<ExportCheckpoint> from_json(std::string_view json_text);
   };
   ```
3. **防篡改与防错配全量校验指纹（`yacut-export-checkpoint-v2`）**：
   - **草稿与编辑器上下文哈希（`yacut-draft-context-v1`）**：`detail::compute_draft_context_hash()` 对规范化整份 `DraftDocument`（`draft::serialize_draft(document_, -1)`）连同 `working_precision`、`working_color_space`、`ColorManagementConfig`（OCIO/LUT 配置）、`resource_root` 与字典序排列的 `registered_effect_packages`（`id / local_path / sha256`）计算确定性 SHA-256；空闲/暂停态 L1 参数或特效包变更时由 `YACutExporter::update_draft_context()` 实时同步刷新；
   - **导出指纹（`yacut-export-checkpoint-v2`）**：`detail::compute_export_fingerprint()` 将上述 `draft_context_hash`、导出区间/画布/总时长、完整 `ExportConfig`（容器/视频/音频/字幕）以及排序去重后的全部外部引用文件元数据（媒体素材、字体、字幕、`.yafx` 包、IDT LUT、OCIO/创意 LUT 的 **存在性 + `file_size` + `last_write_time`**）统一纳入 SHA-256，任意草稿改动、配置变更或磁盘素材替换都会在 `start_from_checkpoint()` 同步被拒绝（返回 `invalid_argument`）。
4. **音画边界无缝拼接、两遍 LUFS 缓存与崩溃残留幂等恢复**：
   - **视频**：续导分段强制 `closed_gop = true`，每段局部 `token.context.id` 从 0 递增写入独立分段（临时分段关闭 `fast_start`），最终 Remux 扫描所有分段并按 `ExportVideoTimeBase` 累加 `seg.start_frame` 与全局 `global_min_slack_ticks`，保证跨段 PTS/DTS 严格单调与 CFR 零抖动；
   - **音频（零 priming 缝）**：分段续导期间由 `PcmStagingCommitter` 按管线原生交错 `float32` 无损追加至 `staging_dir/audio.pcm`；最终合并由 `ContinuousPcmAudioEncoder`（或纯音频 WAV 路径 `finalize_wav_from_pcm()`）从头连续重采样、响度归一化并单次编码为连续目标音频流，彻底消除 AAC priming 拼接缝与限幅器边界跳变；
   - **两遍 LUFS 响度归一缓存**：若启用了 `target_lufs`，Pass 1 计量结果写入 `ExportCheckpoint::measured_lufs`；续导时经 `build_loudness_plan_from_measured()` 直接跳过 Pass 1 沿用同一增益与限幅参数；
   - **崩溃残留 `audio.pcm` 幂等截断**：若上次续导中途遭遇进程崩溃/Jetsam 导致 `audio.pcm` 尾部多写了尚未记入断点的孤儿字节，`validate_checkpoint_locked()` 允许 `actual_bytes >= expected_bytes`（仅拒绝 `< expected_bytes` 截断损坏并返回 `container_read_failed`），并在 `run_resumed_segmented_export()` 追加前执行 `std::filesystem::resize_file(audio_pcm_path, expected_bytes, ec)` + `seekp(expected_bytes)` 精确截断回断点位置，保证重复续导严格幂等。
5. **`YACutExporter` 控制面接口（[`exporter.hpp`](../src/yacut/editor/exporter.hpp)）与 iOS / Android 宿主协作**：
   ```cpp
   core::Expected<ExportCheckpoint> pause_and_checkpoint();
   core::Status start_from_checkpoint(const ExportCheckpoint& checkpoint,
                                      ProgressCallback on_progress = {});
   static void discard_checkpoint(const ExportCheckpoint& checkpoint) noexcept;
   ```
   - 配套 **iOS 宿主协作**（[PreviewEngine.swift](../apps/ios_preview/Sources/PreviewEngine.swift)）：导出中退后台时申请 `UIApplication.shared.beginBackgroundTask(withName: "YACutBackgroundExport")`；到期回调或低内存告警触发 `pauseExportAndSuspendDeep()` → 调用 `exporter.pauseAndCheckpoint()`、将断点 JSON 持久化至 `Caches/YACutResume`、执行 `suspend(with: .deep)` 释放硬件编码与 GPU 资源，并经 `isCheckpointingFlag` 护栏确保后台任务在落盘与深挂起完成后再由 `defer` 释放；回前台自动检测断点并触发 `exporter.start(from:progressHandler:)`（ObjC `startFromCheckpoint:progressHandler:error:`）无缝续导。
   - 配套 **Android 宿主协作**（[PreviewEngine.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/PreviewEngine.kt) + [MediaStoreSaver.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/MediaStoreSaver.kt)）：预览 App 通过 `editor.cloneEditor()` 独立执行后台导出；`onStop` 或 `onTrimMemory(TRIM_MEMORY_UI_HIDDEN / TRIM_MEMORY_BACKGROUND)` 时调用 `exporter.pauseAndCheckpoint()`、将断点 JSON 原子持久化至 `cacheDir/yacut_resume/pending_export_checkpoint.json` 并对预览与导出 Editor 执行 `suspend(YACutSuspendLevel.DEEP)`；回前台 `onStart` 自动检测同草稿断点并调用 `exporter.startFromCheckpoint()` 无损续导（若草稿内容变更则自动调用 `YACutExporter.discardCheckpoint()` 清理残留），导出完成后由 `MediaStoreSaver` 自动写入系统相册 `Movies/YACut/`。

---

## 5. 各平台宿主生命周期接入契约

| 平台 | 监听的系统信号 | 预览态默认动作 | 导出态默认动作 | 回到前台 / 恢复动作 |
| --- | --- | --- | --- | --- |
| **iOS** | `DidEnterBackground` / `DidReceiveMemoryWarning` / `WillEnterForeground` / `MediaServicesWereReset` | 退后台：`suspend(light)`；收内存警告或后台超 15s：`suspend(deep)` | 申请 `beginBackgroundTask`；到期前 `pause_and_checkpoint()` + `suspend(deep)` | `resume_player(metalLayer)`；若有未完成断点则 `start_from_checkpoint()` |
| **Android**（已落地） | `SurfaceHolder.surfaceDestroyed` / `surfaceCreated` / `surfaceChanged` / `onStop` / `onTrimMemory` / `onStart` | `surfaceDestroyed` 同步调用 `replaceSurface(null, 0, 0)`；`onStop`：`suspend(LIGHT)`；`onTrimMemory(RUNNING_*)`：`trimMemory()`，`UI_HIDDEN` / `BACKGROUND` 及以上：`suspend(DEEP)` | `onStop` 或 `onTrimMemory(UI_HIDDEN+)` 时 `pauseAndCheckpoint()` 落盘 `pending_export_checkpoint.json` + `suspend(DEEP)`（如需后台持续导出可由业务方挂载 `ForegroundService`） | `onStart` / `surfaceCreated`：`resumePlayer(..., resumePlayback = false)` 或 `replaceSurface(...)` 刷新首帧；若有有效断点则 `startFromCheckpoint()` |
| **Windows** | `WM_SIZE (SIZE_MINIMIZED)` / `WM_POWERBROADCAST (PBT_APMSUSPEND / PBT_APMRESUMEAUTOMATIC)` / `VK_ERROR_SURFACE_LOST_KHR` / `VK_ERROR_DEVICE_LOST` | 最小化静默跳过；休眠时 `suspend(light)`；`SURFACE_LOST` 触发重建 `VkSurfaceKHR` + `replace_surface()` | 休眠前可 `pause_and_checkpoint()` 防笔记本合盖断电损坏 | 唤醒后 `resume_player()`；WASAPI 自动重开默认设备 |
| **macOS** | `NSWorkspaceWillSleepNotification` / `DidWakeNotification` / `NSApplicationDidChangeScreenParametersNotification` | 休眠 `suspend(light)`；切屏刷新 EDR Headroom 与色彩空间 | 同 Windows，支持合盖前 checkpoint | 唤醒后 `resume_player()`；VT 失效自动 L1 重建 |
| **Linux** | Wayland/X11 Surface 重建 / 休眠唤醒 | `SURFACE_LOST` 触发 `replace_surface()` | 可选 checkpoint | ALSA `-ESTRPIPE` 自动 `resume/prepare` |

---

## 6. 分期实施与门禁验证状态

| 阶段 | 状态 | 范围 | 核心交付 | 自动化验证手段 |
| --- | --- | --- | --- | --- |
| **Phase 1（核心契约 + iOS 闭环）** | **已完成** | `core/error` + `YACutEditor` + `VideoToolbox` + `IosAudioOutput` + `MetalGpuContext` + `YACutSDK` | `session_invalidated` / `surface_lost` / `device_lost`；`suspend` / `resume_player` / `replace_surface` / `trim_memory`；VT `kVTInvalidSessionErr` 自愈；iOS `MediaServicesWereReset` 自愈；`YACut.framework` 与 `YACutPreview` 透出并接入对应 API | `lifecycle_recovery_test` Mock 故障注入单测（`session_invalidated`、连续 `suspend/resume`、`replace_surface`、音频断流降级）+ ASan/UBSan + iOS Simulator 冒烟验证 |
| **Phase 2（导出断点续导）** | **已完成** | `YACutExporter` + `libavformat` Segment Remux + iOS `beginBackgroundTask` 联动 | `ExportCheckpoint`（含 JSON 序列化）、`pause_and_checkpoint()`、`start_from_checkpoint()`、`discard_checkpoint()`、无损 PCM 中间件单次 AAC 拼接、崩溃残留截断与 2-Pass LUFS 缓存 | `export_resume_test` 30%/70% 两次中断续导与一次性导出逐帧 PSNR / 音频连续性 / 总时长 / 2-Pass LUFS 一致性自动化校验 |
| **Phase 3（桌面全平台对齐）** | **已完成** | Vulkan (`SURFACE_LOST` / `DEVICE_LOST`) + Windows `WASAPI` + Linux `ALSA` + macOS 休眠/切屏 | 桌面全平台休眠、设备插拔、`0x0` 最小化静默跳过、TDR 与 `trim_caches()` 恢复闭环 | Mock + 跨平台语法/单测 + macOS/Windows/Linux CI 门禁回归 |
| **Phase 4（Android 原生接入）** | **已完成** | `src/yacut/platform/android/` + `src/yacut/platform/vulkan/`（`VK_KHR_android_surface`）+ `proj/Android/`（`:yacut-sdk` AAR + `:app` APK） | `AndroidVideoSurface`（Vulkan + CPU `ANativeWindow_lock` 兜底）、`AAudioOutput`、`MediaCodecVideoDecoder` / `MediaCodecVideoEncoder`、`register_android_backends()`（`android-arm64` preset，NDK `28.2.13676358`，CMake `3.31.6`，`minSdk=26`/`compileSdk=35`，16KB 页对齐）；`:yacut-sdk` Kotlin/JNI SDK（含 `YACutPerfMetric` 与 `render.*`/`audio.*` 指标）与 `:app` Jetpack Compose 预览 App（[PreviewEngine.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/PreviewEngine.kt) / [SampleDataManager.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/SampleDataManager.kt) / [MediaStoreSaver.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/MediaStoreSaver.kt) / [PerfMetricsOverlay.kt](../proj/Android/app/src/main/kotlin/com/yacut/preview/PerfMetricsOverlay.kt)）全量对接 L1–L4 契约与断点续导 | `cmake --preset android-arm64`（`-Werror` 0 警告）+ `./scripts/android/build-android-preview.sh`（`:yacut-sdk:assembleDebug` + `:app:assembleDebug` 0 警告产出 AAR/APK）+ `clang-tidy-diff` / `jscpd-check` 门禁通过（真机退后台/旋转/分屏/低内存持续回归） |

---

## 7. 关键设计决策记录（已定稿落地）

原草案提出的 4 项开放问题均已在 `master`（`eafb963`）形成定稿并完成代码落地：

1. **错误码粒度（已定稿）**：保持精简，仅新增 `session_invalidated = 104` / `surface_lost = 201` / `device_lost = 202` 三个 `ErrorCode`，不额外增设 `audio_device_lost`。音频硬件断连优先由各平台后端在 L1 内部重开自愈，不可用时无缝降级至墙钟静音并通过 `RuntimeEventKind::{audio_fallback_silent, audio_recovered}`（携带既有 `ErrorCode::audio_failed` / `ok`）通知宿主。
2. **断点续导音频方案（已定稿）**：采用**无损管线原生 `f32` 交错 PCM 暂存（`staging_dir/audio.pcm`）+ 最终合并阶段单次连续重采样/响度归一化/音频编码**（`ContinuousPcmAudioEncoder` / `finalize_wav_from_pcm()`），彻底根除分段 AAC priming 拼接缝与真峰值限幅器边界跳变；未被打断的单段导出走零拷贝/零 Remux 快路径，零额外 PCM 写盘开销。
3. **断点持久化边界（已定稿）**：采用 **SDK 提供序列化与清理原语、宿主掌控持久化与交互策略** 的分层边界——`ExportCheckpoint` 提供 `to_json()` / `from_json()` 与 `YACutExporter::discard_checkpoint()`，由宿主决定是否落盘（如 iOS `PreviewEngine` 持久化至 `Caches/YACutResume`，Android `PreviewEngine` 持久化至 `cacheDir/yacut_resume/pending_export_checkpoint.json`，均支持杀进程重启续导）；引擎侧在续导完成或显式 `cancel()` 时自动清理 `staging_dir`，并在续导启动前对崩溃残留的尾部 `audio.pcm` 执行幂等截断。
4. **锁屏后回前台自动播放策略（已定稿）**：通过 `YACutEditor::resume_player(..., bool resume_playback_if_was_playing = true)` 将决策显式交由宿主——`replace_surface()` 默认传 `true` 保障视图重建/窗口切换无感续播；iOS `PreviewEngine.handleWillEnterForeground()` 与 Android `PreviewEngine.onSurfaceCreated()` / `handleOnStart()` 均显式传入 `resumePlayback = false`，回前台只刷新挂起前书签首帧而不突兀外放声音。
