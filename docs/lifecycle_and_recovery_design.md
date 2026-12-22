# YACut 跨平台 Surface 与硬件资源回收、重建与恢复设计

> **状态**：Phase 1–3 已实施并验证通过；Phase 4（Android 原生接入）待接入
> **基线**：`master`（设计基线 `8319f35`，Phase 1–3 落地于 `771edb9` 之后）
> **目标**：在不破坏 YACut 既有架构美学（`YACutEditor` 单一领域主体、三大终身稳定控制面、无 OS 依赖的纯 HAL、零分配错误路径、`InFlightGuard` 确定性排空）的前提下，系统性补齐 **锁屏、休眠、退后台、视图重建、低内存回收、设备热插拔与 GPU 重置** 等全平台场景下的状态保持与无缝恢复能力，并补全 **后台导出暂停 / 回前台断点续导** 缺席能力。
> **关联文档**：[export.md](export.md)、[lifetime_and_pointer_audit.md](lifetime_and_pointer_audit.md)、[apple_metal_design.md](apple_metal_design.md)、[vulkan_design.md](vulkan_design.md)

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

逐文件核查当前 `master`（`8319f35`）各平台后端与编辑器层的真实处理现状：

| 平台 | Surface / Swapchain | GPU Context / 纹理池 | 硬解 / 硬编 | 音频输出 | 现有能力与主要缺口 |
| --- | --- | --- | --- | --- | --- |
| **iOS** | [ios_video_surface.mm](../src/yacut/platform/ios/ios_video_surface.mm)：退后台阻断提交；**无热换 `CAMetalLayer` 原语** | [metal_gpu_context.mm](../src/yacut/platform/apple/metal_gpu_context.mm)：`reset_pools()` 仅在释放时调用，**退后台未 `CVMetalTextureCacheFlush`** | [videotoolbox_decoder.cpp](../src/yacut/platform/apple/videotoolbox_decoder.cpp) / [videotoolbox_encoder.cpp](../src/yacut/platform/apple/videotoolbox_encoder.cpp)：**未处理 `kVTInvalidSessionErr`** | [ios_audio_output.mm](../src/yacut/platform/ios/ios_audio_output.mm)：已处理 `Interruption` / `RouteChange`；**未监听 `MediaServicesWereReset`** | 锁屏久置唤醒后 VT 会话失效导致永久 `decode_failed`；导出遇后台中断无法续导；无低内存分级释放 |
| **Android**（待接入） | 规划 `ANativeWindow` + Vulkan Surface | 规划 `VulkanGpuContext` + `AHardwareBuffer` | 规划 `AMediaCodec` | 规划 `AAudio` | **必须原生支持无 Surface 挂起、热替换 `ANativeWindow`、硬解重建与 `AAudio` 断连重开** |
| **Windows** | [vulkan_swapchain.cpp](../src/yacut/platform/vulkan/vulkan_swapchain.cpp)：已处理 `OUT_OF_DATE` / `SUBOPTIMAL`；**`SURFACE_LOST` 直接报错** | [vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp)：**未处理 `VK_ERROR_DEVICE_LOST`** | `FFmpegD3D11VAVideoDecoder` / `FFmpegHwVideoEncoder` 无设备失效重建 | [wasapi_audio_output.cpp](../src/yacut/platform/windows/wasapi_audio_output.cpp)：**未处理 `AUDCLNT_E_DEVICE_INVALIDATED`** | 休眠/插拔耳机后 WASAPI 静默停摆，导致音频主时钟卡死；锁屏/TDR 后画面永久 `render_failed` |
| **macOS** | [cocoa_surface.cpp](../src/yacut/platform/macos/cocoa_surface.cpp) / [metal_layer_presenter.mm](../src/yacut/platform/apple/metal_layer_presenter.mm)：支持 `layer.device` 同步；切屏后 EDR 未主动刷新 | 休眠切卡后旧池未主动清理 | 同 iOS（未处理 `kVTInvalidSessionErr`） | [coreaudio_output.cpp](../src/yacut/platform/macos/coreaudio_output.cpp)：未监听默认输出设备变更 | 整体较稳定，但长期休眠或切声卡/外接屏仍有偶发黑屏或无声风险 |
| **Linux** | 同 Vulkan（未处理 `SURFACE_LOST`） | 同 Vulkan（未处理 `DEVICE_LOST`） | VA-API / 软解 | [alsa_audio_output.cpp](../src/yacut/platform/linux/alsa_audio_output.cpp)：未处理 `-ESTRPIPE` 挂起恢复与 `-ENODEV` 重开 | 休眠唤醒后可能无声或渲染报错 |
| **Editor 核心** | `detach_target()` 保留热管线并记录 `preview_bookmark_playhead_` | `release_resources()` 完整释放 `shared_pipeline_` 与 `renderer_` | `ClipDecodeSession` 遇到 `decode_failed` 直接终止，**无会话重建重试** | 仅启动时支持静音兜底，**运行中音频失效未触发重连/平滑降级** | 底子完备，缺少 **错误语义区分、统一 `suspend/resume`、Surface 热替换与导出断点续导** |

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

在现有 [`src/yacut/core/error.hpp`](../src/yacut/core/error.hpp) 的对应分段中仅补充 **3 个可恢复环境错误码**，将“可自愈的环境失效”与“不可恢复的素材/逻辑错误”彻底解耦：

| 分段 | 新增 `ErrorCode` | 语义与触发源 | 上层预期动作 |
| --- | --- | --- | --- |
| 编解码（100–199） | `session_invalidated` | 硬件编解码会话被 OS 回收（iOS `kVTInvalidSessionErr`、Android `MediaCodec.CodecException` 可恢复态、D3D11VA/VA-API 硬件上下文失效） | `ClipDecodeSession` 触发 L1 重建解码器并从最近关键帧补解；导出侧触发 L3/断点保护 |
| 渲染（200–299） | `surface_lost` | 呈现表面失效（`VK_ERROR_SURFACE_LOST_KHR`、宿主 `ANativeWindow` / `CAMetalLayer` 已失效） | 播放器暂停上屏并通知宿主执行 L2 `replace_surface()` |
| 渲染（200–299） | `device_lost` | GPU 设备整体丢失（`VK_ERROR_DEVICE_LOST`、Metal 设备移除） | 触发 L4 全栈重建（销毁 `IRenderer` 与 `shared_pipeline_`）并通知宿主 |

> **审美说明**：不引入复杂异常体系或动态错误对象，完全延续 `ErrorCode` 轻量枚举 + `error_message()` 常量字符串表的设计。

---

### 4.2 L1 后端静默自愈设计

#### A. 硬解码会话失效自愈（VideoToolbox / 未来 MediaCodec）
- **解码器层**（`VideoToolboxDecoder`）：
  - 在 `VTDecompressionSessionDecodeFrame` 与异步回调中显式识别 `kVTInvalidSessionErr`（`-12903`）与 `kVTVideoDecoderMalfunctionErr`（`-12911`）。
  - 捕获后标记 `session_invalidated_ = true`、销毁坏会话，并在 `decode()` / `retrieve()` 返回 `ErrorCode::session_invalidated`（同时保留已解析的 SPS/PPS/VPS 与 `CMFormatDescription` 参数，便于原地重建）。
- **会话协调层**（`RealClipDecodeSession`）：
  - 收到 `ErrorCode::session_invalidated` 时，**自动执行一次透明自愈**：
    1. 重新 `configure()` 硬件解码器（若二次仍失败，回退至 FFmpeg 软解保底，确保绝不黑屏死锁）；
    2. 利用 `ClipDemuxer` 回溯至当前目标 `pts` 之前最近的关键帧（Keyframe），静默快进解码丢弃中间帧，直至重新对齐目标 `pts` 并输出有效帧。
  - 每个解码请求最多自愈 1 次，防止坏码流引起死循环。

#### B. 音频输出断连自愈（全平台统一语义）
- **不阻塞主时钟铁律**：音频硬件故障时，先在后端内部尝试无感重开设备；若当前无可用输出设备（如拔掉唯一声卡），则**平滑切换回墙钟静音模式**，绝不让音频线程空转拖死 `PlaybackClock`。
- 各平台具体实现：
  - **iOS（`IosAudioOutput`）**：新增监听 `AVAudioSessionMediaServicesWereResetNotification` → 销毁旧 `AudioQueue` → 重新配置 `AVAudioSession` → 重建并恢复 `AudioQueue`（带 5ms 淡入防爆音）；`AVAudioSessionRouteChangeNotification` 处理旧设备移除（`OldDeviceUnavailable`）与采样率变更。
  - **Windows（`DesktopAudioOutput` / WASAPI）**：检测 `GetCurrentPadding` / `GetBuffer` / `ReleaseBuffer` / `Start` 返回 `AUDCLNT_E_DEVICE_INVALIDATED` / `AUDCLNT_E_SERVICE_NOT_RUNNING` → 立即释放旧 COM 接口并重新枚举默认端点重开（最多退避重试 3 次，失败后由音频回调回落静音并上报降级）。
  - **macOS（`DesktopAudioOutput` / CoreAudio）**：监听 `kAudioHardwarePropertyDefaultOutputDevice` 变更刷新硬件延迟；`AudioQueueStart` 失败时重建队列。
  - **Linux（`AlsaAudioOutput`）**：写循环显式处理 `-EPIPE`（underrun → `snd_pcm_prepare`）、`-ESTRPIPE`（系统休眠恢复 → 轮询 `snd_pcm_resume` 失败则 `snd_pcm_prepare`）与 `-ENODEV`（设备移除 → 重开或降级静音）。

#### C. Swapchain / Drawable 瞬态容错
- **Vulkan（`VulkanSwapchain`）**：
  - 窗口最小化或尺寸为 `0×0` 时直接静默跳过提交返回 `ok`（不报错、不销毁管线）。
  - `vkAcquireNextImageKHR` / `vkQueuePresentKHR` 返回 `VK_ERROR_SURFACE_LOST_KHR` 映射为 `ErrorCode::surface_lost`；`VK_ERROR_DEVICE_LOST` 映射为 `ErrorCode::device_lost`。
- **Apple Metal（`MetalLayerPresenter` & `MetalGpuContext`）**：
  - `[layer nextDrawable]` 返回 `nil`（退后台瞬间或高负载抢占）时静默跳过当前帧，不作为 `render_failed` 终止播放器。
  - 新增 `MetalGpuContext::trim_caches()`：调用 `CVMetalTextureCacheFlush(cache, 0)` 并清空空闲纹理池（不破坏在途帧引用，借助既有 `FrameBufferPool` 共享壳机制天然安全）。

---

### 4.3 L2 & L3：统一生命周期原语（`YACutEditor` 极简扩展）

不破坏 `YACutEditor` 现有的 `attach_*` / `retarget_to_*` / `detach_target` / `release_resources` 语义，仅在其上补充 **3 个正交、低侵入的生命周期原语**：

```cpp
namespace yacut::editor {

enum class SuspendLevel : std::uint8_t {
  // 轻挂起（短时锁屏 / 切后台 / 页面暂离）：
  // 停播放泵、停音频输出、解绑或静默 Surface、清理瞬态 GPU 缓存池；保留热 Reader/Decoder，回前台毫秒级恢复。
  light = 0,
  // 深挂起（长时退后台 / MemoryWarning / TrimMemory）：
  // 记录 playhead 与播放意图，彻底释放全部 Reader/Decoder/GPU 渲染器与纹理池（复用 release_resources()），
  // 仅保留轻量的 DraftDocument、EffectParams 与恢复书签，内存降至最低防系统强杀。
  deep,
};

enum class RuntimeEventKind : std::uint8_t {
  surface_lost = 0,       // 需宿主提供新 Surface 调用 replace_surface / resume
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

// 挂起与恢复（在 YACutEditor 上新增）
// 1. 轻/深挂起：自动记录当前形态、playhead 书签与 was_playing 意图；幂等可重入。
core::Status suspend(SuspendLevel level = SuspendLevel::light);

// 2. 恢复预览：可传入原 Surface 或重建后的新 Surface（与可选新 AudioOutput）；
//    自动重建缺失管线/渲染器，seek 到挂起前书签刷新首帧，并按 resume_playback_if_was_playing 恢复播放。
core::Status resume_player(const std::shared_ptr<hal::VideoSurface>& surface,
                           std::shared_ptr<hal::IAudioOutput> audio_output = nullptr,
                           PlayerConfig config = {},
                           bool resume_playback_if_was_playing = true);

// 3. 热替换 Surface（专为 Android surfaceDestroyed/surfaceCreated、视图树重建、VK_SURFACE_LOST 设计）：
//    若当前在播放中，自动停泵→解绑旧 Surface→绑定新 Surface→首帧同步刷新→无缝恢复播放；
//    传 nullptr 表示仅安全摘除已失效的 Surface（进入“无 Surface 挂起态”），等待新 Surface 到来。
core::Status replace_surface(const std::shared_ptr<hal::VideoSurface>& new_surface);

// 4. 仅释放瞬态缓存（响应轻度内存告警，不中断当前附着态）。
void trim_memory() noexcept;

// 5. 注册运行时生命周期/故障事件回调（锁外触发）。
void set_runtime_event_callback(RuntimeEventCallback callback);

}  // namespace yacut::editor
```

#### 状态流转图（复用既有 `EditorTarget`，不增设冗余状态机）

```mermaid
stateDiagram-v2
    [*] --> Idle: create() + load()
    Idle --> Player: attach_surface()
    Player --> Player: replace_surface(new_surf)\n[换层 + 恢复书签 + 保持播放态]
    Player --> SuspendedLight: suspend(light) / replace_surface(nullptr)\n[保留热管线 + 记书签/was_playing + trim_caches]
    Player --> SuspendedDeep: suspend(deep)\n[release_resources + 记书签/was_playing]
    SuspendedLight --> SuspendedDeep: suspend(deep) [收到 MemoryWarning]
    SuspendedLight --> Player: resume_player(surf) / replace_surface(new_surf)
    SuspendedDeep --> Player: resume_player(surf)\n[自动重建 Renderer & Pipeline + seek(bookmark)]
```

#### 为什么这套设计不破坏原架构审美？
- `suspend(light)` 内部**直接复用 `detach_target()`**（额外增加 `renderer_->trim_caches()` 与记录 `was_playing_`）；
- `suspend(deep)` 内部**直接复用 `release_resources()`**（保留 `preview_bookmark_playhead_` 与 `was_playing_`）；
- `resume_player()` 内部**直接复用 `attach_player_impl(..., restore_bookmark=true)`**，并在 `was_playing_ && resume_playback_if_was_playing` 时调用 `player_->play()`；
- `replace_surface(nullptr)` 等价于 `suspend(light)`，`replace_surface(new_surf)` 等价于 `detach_target()` + `attach_player_impl(new_surf, prev_audio, prev_cfg, restore_bookmark=true)`！
- **所有复杂排空、超时收尸（`OrphanedSession`）、书签恢复全部 100% 走原有单一路径，零重复逻辑**。

---

### 4.4 后台导出暂停与回前台断点续导（当前缺席能力补全设计）

这是移动端（尤其 iOS / Android）视频剪辑导出最关键的生产能力：用户导出一条 3 分钟 4K 视频，中途回微信或锁屏，**绝不能让已经导了 80% 的进度直接作废重来**。

#### 为什么“仅暂停线程、保活编码器与 Muxer”在移动端行不通？
1. **iOS 后台约 30 秒强制挂起进程**，锁屏后系统会回收 `VTCompressionSession`，回前台原会话直接报 `kVTInvalidSessionErr`；
2. 进程在后台随时可能被 Jetsam / Android LMK 杀掉，若只存在内存中，进度全部丢失；
3. MP4 容器未 `write_trailer()` 前的半成品 `.part` 文件缺少 `moov` 原子，无法直接继续往后追加帧。

#### 推荐架构：GOP 边界分段封口 + 零重编 Remux 断点续导（Segment-Checkpoint Export）

利用 YACut 现有的 `ExportConfig::{export_in, export_out}`、`.part` 暂存目录机制以及 `libavformat` 封装能力，设计极简、零画质损失的断点续导模型：

```mermaid
flowchart LR
    S0["开始导出 [0, T)"] --> W0["写分段 seg_000.mp4\n实时推进 committed_pts"]
    W0 -- "正常完成" --> F0["单段直接 atomic_replace\n零额外拷贝开销!"]
    W0 -- "退后台 / pause_for_resume()" --> P0["在当前帧排空编码器\n写 trailer 封口 seg_000.mp4\n保存 ExportCheckpoint (JSON/内存)\n释放 Encoder/Decoder/GPU"]
    P0 -- "回前台 resume(checkpoint)" --> W1["重建编码器与管线\n从 checkpoint.next_video_frame_index\n与 next_audio_sample 续写 seg_001.mp4"]
    W1 -- "再次退后台" --> P1["封口 seg_001.mp4\n追加至 checkpoint.segments"]
    W1 -- "全部分段完成" --> M["libavformat 零重编 Remux\n(av_read_frame -> av_interleaved_write_frame)\n生成单一 fast_start 成片 + 原子替换\n清理所有 seg_*.mp4"]
```

#### 核心细节与零瑕疵保证

1. **零重编、零额外开销（正常路径 0 成本）**：
   - 未被打断的导出只有 1 个分段，直接复用现有 `atomic_replace_file` 原子重命名，**与现有导出性能完全一致**；
   - 发生过断点暂停的导出，最终合并阶段使用 `libavformat` Packet-Level Stream Copy（不解码、不重编码），100MB 视频合并耗时 < 200ms，画质 100% 无损。
2. **断点数据结构（`ExportCheckpoint`）**：
   ```cpp
   struct ExportCheckpoint {
     std::uint32_t schema_version = 1;
     std::string output_path;
     std::string staging_dir;                 // 同目录隐藏暂存目录 .<stem>.yacut_resume/
     std::string draft_fingerprint;           // 草稿内容 + ExportConfig 校验哈希（防篡改/错配）
     std::uint64_t next_video_frame_index = 0;// 下一待编码视频帧序号（按 RationalFps 精确还原 PTS）
     std::int64_t next_audio_sample = 0;      // 下一待编码音频采样序号（精确到样本，无漂移）
     std::optional<double> measured_lufs;     // 若启用两遍响度归一且 Pass 1 已完成，缓存综合响度免重算
     std::vector<std::string> segment_paths;  // 已封口的有效分段文件列表（seg_000.mp4, seg_001.mp4...）
     std::chrono::nanoseconds export_in{0};
     std::chrono::nanoseconds export_out{0};
   };
   ```
3. **音画边界无缝拼接（防拼接处爆音/丢帧/时间戳跳变）**：
   - **视频**：每个分段起始强制写入 IDR 关键帧（`closed_gop = true`），且所有分段共享同一 `ExportVideoOptions`（相同分辨率、像素格式、SPS/PPS/VPS、色彩 VUI、时间基 `time_base`）；合并时为第 $k$ 段视频包累加精确帧偏移 `seg_start_pts`，确保 `PTS/DTS` 严格单调连续。
   - **音频（关键！）**：AAC 帧为固定 1024 样本块且带编码器 priming delay（约 1024–2112 样本）。若按分段分别编码 AAC 再硬拼，拼接处可能产生几十毫秒静音缝或爆音。
     - **方案**：
       - **优先策略**：中间分段音频采用 **无损 PCM（`.mov`/独立 `.wav` 暂存）或极低开销暂存**，合并阶段统一单次编码为连续 AAC 流（手机端 3 分钟立体声 AAC 硬件编码耗时仅 ~0.3s！彻底根除 AAC priming 拼接缝）；
       - 或对纯音频导出直接续写 PCM/WAV 后尾部统一封口。
   - **两遍 LUFS 响度归一兼容**：若用户开启了 `target_lufs`，Pass 1 计量结果写入 `ExportCheckpoint::measured_lufs`；即使在 Pass 2 阶段退后台，回前台续导时直接跳过 Pass 1 沿用同一增益，保证前后分段响度完全一致！
4. **`YACutExporter` 控制面新增极简接口**：
   ```cpp
   // 在当前帧排空编码器、封口已完成分段、释放编解码/GPU 资源并返回可持久化断点。
   core::Expected<ExportCheckpoint> pause_and_checkpoint();

   // 从断点恢复导出（可跨 suspend/deep 甚至跨进程重启；校验 draft_fingerprint 匹配）。
   core::Status start_from_checkpoint(const ExportCheckpoint& checkpoint,
                                      ProgressCallback on_progress = {});

   // 主动放弃未完成断点并清理磁盘暂存分段。
   static void discard_checkpoint(const ExportCheckpoint& checkpoint) noexcept;
   ```
   - 配套 **iOS 宿主协作**：导出进行中退后台时，App 申请 `UIApplication.beginBackgroundTask` 获取约 25–30s 窗口；若快到 `expirationHandler` 仍未导出完成，立刻调用 `exporter.pause_and_checkpoint()`（封口仅需 < 300ms），彻底释放硬编/GPU 资源避免被系统强杀，并将 `ExportCheckpoint` 落盘；用户切回前台时自动 `start_from_checkpoint()` 无缝续导！

---

## 5. 各平台宿主生命周期接入契约

| 平台 | 监听的系统信号 | 预览态默认动作 | 导出态默认动作 | 回到前台 / 恢复动作 |
| --- | --- | --- | --- | --- |
| **iOS** | `DidEnterBackground` / `DidReceiveMemoryWarning` / `WillEnterForeground` / `MediaServicesWereReset` | 退后台：`suspend(light)`；收内存警告或后台超 15s：`suspend(deep)` | 申请 `beginBackgroundTask`；到期前 `pause_and_checkpoint()` + `suspend(deep)` | `resume_player(metalLayer)`；若有未完成断点则 `start_from_checkpoint()` |
| **Android** | `SurfaceHolder.surfaceDestroyed` / `surfaceCreated` / `onStop` / `onTrimMemory` / `onStart` | `surfaceDestroyed`：`replace_surface(nullptr)`；`onTrimMemory(BACKGROUND)`：`suspend(deep)` | 前台服务（ForegroundService）可继续导，否则 `onStop` 时 `pause_and_checkpoint()` | `surfaceCreated`：`replace_surface(newSurface)` 或 `resume_player(newSurface)` |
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
| **Phase 4（Android 原生接入）** | **待接入** | `src/yacut/platform/android/` + `proj/Android/` | `ANativeWindow` + Vulkan + `AMediaCodec` + `AAudio` 直接对接上述同一套 L1–L4 契约 | 真机退后台 / 旋转 / 分屏 / 低内存回归 |

---

## 7. 待审议开放问题

1. **错误码粒度**：`session_invalidated` / `surface_lost` / `device_lost` 三个新错误码是否足够清晰，还是希望进一步细分 `audio_device_lost`？
2. **断点续导音频方案**：对于中途暂停过的导出，是否接受“分段期间音频暂存无损 PCM，最终合并时单次编码连续 AAC”（彻底零拼接缝、几乎无额外耗时），还是要求纯分段 AAC 拼接？
3. **断点持久化边界**：`ExportCheckpoint` 是仅由 SDK 提供序列化（JSON）辅助让宿主决定是否落盘支持“杀进程后重启续导”，还是由 SDK 自动管理暂存目录清理策略？
4. **锁屏后回前台自动播放策略**：`resume_player()` 默认保持暂停（只刷出挂起前那一帧，避免用户切回 App 突然外放声音）还是默认按挂起前 `was_playing` 自动续播？（当前草案通过参数 `resume_playback_if_was_playing` 交给宿主决策，iOS 建议默认 `false` 仅刷帧不突兀出声。）
