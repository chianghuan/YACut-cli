# YACut 跨平台架构与硬件加速规划（GPU / 音频 DSP）

> **状态**：设计规划与落地基线（Windows / macOS / Linux / iOS 15+ / Android 8.0+ 主体均已落地）。Windows / macOS / Linux / iOS / Android 后端、Metal / Vulkan 完整渲染、`apps/yacut_cli/`（`yacut` CLI）、`proj/iOS/`（`YACut.framework` + `YACutPreview`）以及 [proj/Android/](../proj/Android/README.md)（`:yacut-sdk` Kotlin/JNI AAR + `:app` Jetpack Compose 预览 App）均已落地；鸿蒙（OHOS）与 Android 可选增强（`AHardwareBuffer` 外部纹理零拷贝 / `AImageDecoder`）为后续规划。
> **关联模块**：`yacut::hal`、`yacut::core`、`yacut::pipeline`、`yacut::editor`、`yacut::platform`

---

## 1. 跨平台目标与分层矩阵

引擎核心层（`core/`、`hal/`、`draft/`、`ffmpeg/`、`pipeline/`、`editor/`）保持纯标准 C++20 与 POSIX/Win32 隔离（业务源码零平台宏），原生硬件能力全部通过 `BackendRegistry` 与 `src/yacut/platform/<os>/` 按平台插拔。

目标覆盖 **6 个平台**：

| 平台 | 定位 | 目录 | 无头导出 / CLI 状态 | 硬件编解码（现状/规划） | 图片编解码 | 音频播放输出 | GPU / 上屏（现状） |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **Windows** | 桌面预览、离线导出与 CLI | `platform/windows/` | C++ API 与 `apps/yacut_cli/` 已实现 | D3D11VA 硬解 + `FFmpegHwVideoEncoder` 硬编（NVENC/QSV/AMF/MF，均已实现）+ 软解/软编 | WIC（已实现）+ FFmpeg | WASAPI（已实现） | Vulkan（已实现）+ Win32 |
| **macOS** | 桌面预览、离线导出与 CLI | `platform/apple/` + `platform/macos/` | C++ API 与 `apps/yacut_cli/` 已实现 | VideoToolbox 硬解与 `VideoToolboxVideoEncoder` 硬编（均已实现）+ 软解/软编 | ImageIO（已实现）+ FFmpeg | CoreAudio（已实现） | Metal（已实现）+ AppKit |
| **iOS** | 移动端嵌入式引擎与 SDK（iOS 15.0+，已落地） | `platform/apple/` + `platform/ios/` + `proj/iOS/` | `YACut.framework` / `YACut.xcframework`（离线导出与断点续导已实现，纯 LGPL 精简 FFmpeg） | VideoToolbox 硬解与硬编（复用 `apple/`，含会话失效恢复）+ 纯 LGPL FFmpeg 软解 | ImageIO（复用 `apple/`，含 HEIC & EXIF，已实现）+ FFmpeg | `AudioQueue` + `AVAudioSession`（已实现，`ios_audio_output.mm`） | Metal 零回读 + `CAMetalLayer`（`IosVideoSurface` + `MetalLayerPresenter`，iOS 16+ 支持 HDR EDR，已实现） |
| **Android** | 移动端嵌入式引擎与 SDK（Android 8.0+ / API 26+，已落地） | `platform/android/` + `proj/Android/` | `:yacut-sdk` AAR + `:app` APK（离线导出与断点续导已实现，纯 LGPL 精简 FFmpeg 7.1.1，NDK `28.2.13676358` / CMake `3.31.6` / `minSdk=26` / `compileSdk=35` / `arm64-v8a` 16KB 页对齐） | `AMediaCodec` 硬解（H.264/HEVC/VP9/AV1）与硬编（H.264/HEVC 8-bit，含会话失效恢复，已实现）+ 纯 LGPL FFmpeg 软解/软编 | FFmpeg（已实现）；`AImageDecoder`（规划） | `AAudio`（已实现，`aaudio_audio_output.cpp`，Float32 优先 + 软膝限幅 + 5ms 淡入 + 断连自愈） | Vulkan 零回读 + `ANativeWindow`（`AndroidVideoSurface` + `VK_KHR_android_surface` + Post-ODT 字幕叠层，无 Vulkan 自动回落 `ANativeWindow_lock` RGBA8，已实现）；`AHardwareBuffer` 零拷贝（规划） |
| **Linux** | 无头 CLI / 云端批量渲染 / 嵌入式 | `platform/linux/` | C++ API 与 `apps/yacut_cli/` 已实现 | `linux_backends.cpp` 已接入 NVDEC/VA-API/V4L2 M2M 硬解与硬编 + 软解/软编 | FFmpeg | ALSA（已实现，`alsa_audio_output` 动态加载 `libasound`，透明兼容 PipeWire/PulseAudio） | 无头 Vulkan（已实现）+ CPU 兜底 |
| **鸿蒙（OHOS / HarmonyOS NEXT）** | 移动端嵌入式引擎（预留） | `platform/ohos/` | 预留 | AVCodec Kit（规划） | Image Kit + FFmpeg（规划） | OHAudio（规划） | Vulkan / GLES3 + XComponent（规划） |

> **说明**：`core/CMakeLists.txt` 中 `UNIX` 分支已提供 POSIX 原子写（`atomic_file_posix.cpp`）与 `prctl(PR_SET_NAME)` 线程命名（`thread_name_linux.cpp`），天然兼容 Linux 与鸿蒙（musl libc + Linux 内核）。

---

## 2. 视频 GPU 加速设计（色彩转换 + 多轨合成）

当前视频 CPU 兜底链路的主要热点集中在 **逐像素色彩转换（YUV→BGRA）** 与 **`DesktopCpuRenderer`（逐像素几何缩放 + 多轨 Alpha 混合）**。

### 2.1 Phase 1 管线形态（先不引入外部纹理直接导入与 HDR）

进入 GPU 阶段后，**不再在 CPU 上做 YUV→RGBA 转换后再上传**，而是把解码产物直接按紧凑平面上传 GPU，在 Shader 内合并完成色彩转换与合成：

```mermaid
flowchart LR
    D["ClipDecoder\n(YUV420P / NV12)"] --> U["ColorNormalizeOp\n上传 R8 / RG8 平面纹理\n(1.5 B/px) + GPU 色转/朝向归一化"]
    I["ImageLoadOp\n(BGRA8 静态图)"] --> U2["上传 RGBA8 纹理"]
    U --> C["CompositorOp / GPU Effect Pass\n变换 + Alpha 混合\n(+ 未来 LUT / 滤镜 / 转场)"]
    U2 --> C
    C --> P["PreviewSink：直接呈现 Swapchain\n(避免 CPU 回读)"]
    C --> E["ExportSink：GPU RGBA->NV12 Pass\n回读 1.5 B/px 送编码器"]
```

这一形态的直接收益：
1. **上传带宽降低 62.5%**：上传 `YUV420P`（3 张 `R8`）或 `NV12`（`R8` + `RG8`）仅 `1.5 B/px`，远低于 `RGBA8` 的 `4 B/px`。
2. **降低 CPU 色彩转换开销**：BT.709 / BT.601 矩阵与 Limited/Full Range 展开直接在 Fragment / Compute Shader 中与采样合并完成，CPU 侧色转耗时显著降低。
3. **导出回读同样降 62.5%**：离线导出在 GPU 端完成 `RGBA → NV12` 转换后再回读给软/硬编码器，大幅降低 PCIe / 内存带宽压力。
4. **无 GPU 优雅降级**：保留 `platform/common/cpu_renderer` 与 CPU SIMD 色彩/几何内核作为兜底，无 GPU 的 Linux 容器或 CI 环境自动走 CPU 链路，无需上层切换业务代码。

### 2.2 跨 6 平台 GPU 后端技术选型对比

| 备选路线 | 6 平台覆盖方式 | 优势 | 权衡与代价 |
| --- | --- | --- | --- |
| **方案 A：极简 NLE 专用 RHI（Metal + Vulkan，可选 GLES3 兜底）** | **Metal** 覆盖 macOS / iOS；**Vulkan** 覆盖 Windows / Linux / Android / 鸿蒙（OHOS 原生支持 Vulkan 1.1+ 与 GLES3） | NLE 渲染以 2D 纹理、离屏 FBO 与全屏/Compute Pass 为主，无需 3D PBR 场景图；单后端仅约 1500–2500 行；**包体极小、无头 Linux CLI 友好，且未来对接各平台外部纹理导入（`CVMetalTextureCache` / `AHardwareBuffer` / `OH_NativeBuffer` / D3D-Vulkan）控制力最强** | 需维护 2 套图形后端，Shader 经 `shaderc` / `SPIRV-Cross` 在构建期生成 SPIR-V 与 MSL |
| **方案 B：Google Dawn（WebGPU）** | D3D12（Win）+ Metal（Apple）+ Vulkan（Linux / Android / 鸿蒙） | 统一 WGSL Shader、现代显式 API、原生无头离屏渲染极佳、无 3D 引擎包袱 | 第三方体量与编译链较重；鸿蒙 NDK 交叉编译与私有外部纹理导入（如 `OH_NativeBuffer`）适配成本较高 |
| **方案 C：Google Filament（整套或仅用 `backend` 驱动层）** | Metal + Vulkan + OpenGL / GLES | 现成的跨平台驱动抽象与材质编译工具链（`matc`）；若未来做重度 3D 相机/粒子/3D 文字可直接复用 | 整套偏向 3D PBR 引擎，包体与构建复杂度较高；仅抽取内部 `backend` 存在版本升级耦合 |

**选型倾向**：
- 若核心定位聚焦 **2D/2.5D 专业 NLE（色转、多轨合成、LUT、转场、滤镜、字幕、关键帧 + Agent CLI 轻量分发 + 各平台外部纹理导入）**，推荐 **方案 A（极简 Metal + Vulkan RHI）**。
- 若明确规划引入 **完整 3D 渲染管线（3D 贴纸、光照、粒子、3D 相机运镜）**，则优先评估 **方案 C（Filament）**。

### 2.3 执行器与线程亲和性

`hal/renderer.hpp` 中的 `IGpuContext::executor()` 已预留渲染执行器亲和契约。落地 GPU 时：
- 使用固定单 OS 线程的专用提交执行器（当前以 1 线程 `ThreadPoolExecutor` + `SerialExecutor` 实现，源码中不存在独立的 `DedicatedThreadExecutor` 类型），替代当前跑在通用线程池上的 `SerialExecutor render{pool}`；
- **硬性收益**：
  - OpenGL / GLES 上下文严格绑定固定 OS 线程，绝不发生上下文线程漂移；
  - Metal / Vulkan 在单一专用线程录制与提交命令队列，消除多线程竞争，确保帧序号与 `completion_fence`（D14）生命周期严格确定；
  - 容器 IO、解码与音频处理仍保持在独立线程池并行推进，GPU 线程仅承担轻量的命令编码与提交。

### 2.4 分阶段演进路径

- **Phase 1（已落地）**：专用单线程 GPU 提交执行器 + GPU Texture 上传（16 种核心 8/10-bit 像素格式）+ GPU 色转/多轨合成 + 导出端 GPU `NV12` / `P010` / `BGRA8` 回读已在 Metal / Vulkan 全面落地。
- **Phase 2（外部纹理互操作，桌面 / Linux / iOS 15+ 已落地，Android `AHardwareBuffer` / OHOS 规划）**：已启用 `IGpuContext::import_texture(ExternalTexture)` 与导出零回读直通，落地 Apple `CVPixelBuffer`（macOS / iOS 8/10-bit 导入 + `IOSurface` 导出直通）、Windows `D3D11VA ↔ Vulkan`（`VK_KHR_external_memory_win32`）与 Linux `VA-API DMA-BUF ↔ Vulkan`（`VK_EXT_external_memory_dma_buf`）；Android 原生 Vulkan 上屏（`VK_KHR_android_surface`）与 `AMediaCodec` 已落地，Android `AHardwareBuffer` 外部纹理零拷贝与鸿蒙 `OH_NativeBuffer` 随后续版本补齐。
- **Phase 3（渲染效果、字幕叠层与 HDR，核心已落地）**：3D LUT / OCIO（ACES 2.0）、转场、`.yafx` 滤镜特效（`EffectOp`）、Post-ODT 字幕叠层以及 10-bit PQ / HLG `rgba16f` 线性工作空间与 HDR 监视器直通均已落地；`MaskApplyOp` 仍为透传待后续补齐。

---

## 3. 音频合成与处理链路加速策略（DSP / SIMD）

### 3.1 能耗与算力结构分析

在 NLE 引擎中，视频与音频的算力占比存在数量级差异：
- **基础多轨混音极轻**：以 48kHz / float32 / 立体声为例，每秒仅 `96,000` 个采样点，每 10ms 音频块仅 `480 帧 × 2 声道`。即使 8 条音轨叠加混音 + 增益 + 淡入淡出 + 软限幅，在现代移动端小核上单块耗时也仅约 **0.05 ~ 0.2ms（CPU 占用通常 < 1%）**。移动端发热大户（90%+）在于视频解码、色转与像素合成，而非基础混音。
- **音频链路真正吃算力的环节**：高质量变采样率重采样、变速不变调（Time-Stretch）、复杂卷积混响，以及 AI 人声分离/降噪。

### 3.2 为什么 NLE 混音链路不走移动端硬件 Audio DSP Offload

手机 SoC 上的低功耗音频协处理器（如高通 Hexagon DSP Offload）主要针对「单流 MP3/AAC 息屏长播放」设计，不适合作为 NLE 混音主路径：
1. **能力不匹配**：不支持多轨动态增删、任意倍率实时变速、倒放、精确到 sample 的非线性拼接与关键帧增益包络；
2. **预览与导出一致性要求**：NLE 必须保证实时预览与离线导出（含无头 CLI 导出）听感一致、可复现，依赖不可控的厂商私有硬件 DSP 管线会破坏跨平台与预览/导出一致性。

### 3.3 分层优化路线（按投入产出比排序）

1. **第一层：CPU SIMD 向量化 + 平台 DSP 数学库（最核心，覆盖全部 6 平台）**
   - 对 `AudioMixer` 与音频效果中的热循环（多轨乘加 `dst[i] += src[i] * gain`、淡入淡出包络、软限幅、`float32 ↔ int16` 转换）采用对齐平面布局与 SIMD 加速：
     - **macOS / iOS**：直接调用系统 **Accelerate / `vDSP`**（系统级硬件优化，零三方依赖）；
     - **Android / 鸿蒙 / ARM Linux**：**ARM NEON**；
     - **Windows / x86 Linux**：**SSE4 / AVX2**。
   - 在保持预览与离线导出完全确定性的前提下，将混音与 DSP 算力消耗再压低 4–8 倍，达到几乎可忽略的发热水平。

2. **第二层：音频硬件低延迟回调直通（降低系统播放功耗）**
   - 保持内部统一 **48kHz / float32** 处理，并在各平台接入原生回调式低延迟音频接口，避免操作系统音频服务做不必要的二次重采样与多层拷贝：
     - Windows：**WASAPI**（已实现，`src/yacut/platform/windows/wasapi_audio_output.cpp`）
     - macOS：**CoreAudio / `AudioQueue`**（已实现，`src/yacut/platform/macos/coreaudio_output.cpp`）
     - iOS：**`AudioQueue` + `AVAudioSession`**（已实现，`src/yacut/platform/ios/ios_audio_output.mm`，3×20ms 缓冲 + 软膝限幅 + 5ms 淡入防爆音）
     - Android：**AAudio**（已实现，`src/yacut/platform/android/aaudio_audio_output.cpp`，API 26+ 低延迟共享流、`2×burst` 缓冲、Float32 优先 / `PCM_I16` 降级、0.85 软膝限幅 + 5ms 淡入防爆音，独立恢复线程自愈断连）
     - 鸿蒙：**OHAudio**（`OH_AudioStreamBuilder`）
     - Linux：**ALSA**（已实现，`src/yacut/platform/linux/alsa_audio_output.{hpp,cpp}` 动态加载 `libasound`，透明兼容 PipeWire / PulseAudio / 嵌入式 ALSA）

3. **第三层：重度 AI 音频处理下沉 NPU（远期按需）**
   - 若未来引入 AI 降噪、人声分离、智能响度分析等重计算节点，再通过 `BackendRegistry` 按平台接入推理硬件（Apple CoreML / ANE、Android NNAPI、鸿蒙 MindSpore Lite / NPU、桌面 ONNX Runtime），与实时混音核心保持解耦。

---

## 4. 平台硬编解码与音频后端故障恢复机制（已落地）

各原生硬件后端均已针对休眠唤醒、退后台资源回收、设备热插拔与系统媒体服务重启建立有界自愈机制（详见 [生命周期与恢复设计](lifecycle_and_recovery_design.md)）：

| 平台 / 子系统 | 监测故障码或系统事件 | 恢复与降级策略 |
| --- | --- | --- |
| **Apple VideoToolbox 解码 / 编码**<br>`platform/apple/videotoolbox_{decoder,encoder}.cpp` | 解码：`kVTInvalidSessionErr`（`-12903`）、`kVTVideoDecoderMalfunctionErr`（`-12911`）；<br>编码：`kVTInvalidSessionErr`（`-12903`）、`kVTVideoEncoderMalfunctionErr`（`-12912`） | 命中后原子标记 `session_invalidated_`、执行 `teardown_broken_session()` 仅拆除损坏会话而保留参数集/编码配置，向上统一返回 `core::ErrorCode::session_invalidated`。解码侧由 `RealClipDecodeSession::recover_after_session_invalidated()` 执行两级有界恢复：先原地 `configure()` 重建硬件会话并清空预读从最近关键帧追帧对齐目标 PTS，失败则自动降级至 `FFmpegSoftVideoDecoder` 软解追帧；编码侧交由导出控制面触发断点保护或重建会话。 |
| **iOS `AudioQueue` 音频输出**<br>`platform/ios/ios_audio_output.mm` | `AVAudioSessionMediaServicesWereResetNotification`、`AVAudioSessionRouteChangeNotification`（`OldDeviceUnavailable` / 硬件采样率变化）、`AVAudioSessionInterruptionNotification` | 采用 3×20ms `AudioQueue` + 0.85 软膝限幅（`tanh` 压缩至 ±0.985 + NaN/Inf 净化）+ 5ms 淡入防爆音。`MediaServicesWereReset` 触发 `rebuild_and_restart_locked()` 销毁旧队列、重建 `AVAudioSession` 与队列并在先前播放态自动带淡入无缝重启；路由变化或采样率切换时刷新延迟并施加 5ms 淡入，若队列停止（`kAudioQueueProperty_IsRunning == 0`）则唤醒或重建；电话/闹钟中断自动 `AudioQueuePause` 并在中断结束后重启或重建。 |
| **Android `AMediaCodec` 解码 / 编码**<br>`platform/android/mediacodec_video_{decoder,encoder}.cpp` | 解码：`AMEDIACODEC_ERROR_RECLAIMED`、`AMEDIACODEC_ERROR_INSUFFICIENT_RESOURCE`、`AMEDIA_ERROR_UNKNOWN` / `INVALID_OBJECT` / `INVALID_OPERATION` 等运行期致命错误；<br>编码：启动后 `dequeue`/`queue`/排空遇到的系统回收或致命错误 | 命中后原子标记 `session_invalidated_`、执行 `teardown_broken_session()` 销毁坏实例并向上统一返回 `core::ErrorCode::session_invalidated`。解码侧复用 `RealClipDecodeSession::recover_after_session_invalidated()` 先 1× 原地重建硬件会话并从最近关键帧追帧，失败自动降级纯 LGPL `FFmpegSoftVideoDecoder`；编码侧暴露 `session_invalidated()` 交由导出控制面处理或断点保护。 |
| **Android `AAudio` 音频输出**<br>`platform/android/aaudio_audio_output.cpp` | `error_callback` 捕获 `AAUDIO_ERROR_DISCONNECTED`（耳机/蓝牙路由切换）；`AAudioStream_requestStart` 失败 | 采用 API 26+ 共享模式（优先 `PCM_FLOAT` + `LOW_LATENCY`，逐级降级至 `NONE` / `PCM_I16`）、`2×burst` 缓冲 + 0.85 软膝限幅 + 5ms 淡入。`start()` 失败时原地重建流重试 1 次；运行中断连绝不在 AAudio 回调内关闭流，而是唤醒独立 `recovery_thread_` 按 `{50ms, 150ms, 300ms}` 有界退避最多重试 3 次重建并带 5ms 淡入重启（响应 `stop()`/`close()` 立即中断），全败后释放流交由 `PlaybackClock` 切回静音墙钟。 |
| **macOS `CoreAudio` 音频输出**<br>`platform/macos/coreaudio_output.cpp` | `kAudioHardwarePropertyDefaultOutputDevice` 默认输出设备变更；休眠唤醒或声卡热插拔导致 `AudioQueueStart` 失败 | 注册 `AudioObjectAddPropertyListener` 监听默认输出设备变化，回调 `default_device_changed()` 实时刷新硬件与队列总延迟（`refresh_latency()`）；`start()` 遇到队列失效时自动 `dispose_queue_locked()` 并原地重建 `AudioQueue` 重试一次。 |
| **Windows WASAPI 音频输出**<br>`platform/windows/wasapi_audio_output.cpp` | `AUDCLNT_E_DEVICE_INVALIDATED`（`0x88890004`）、`AUDCLNT_E_SERVICE_NOT_RUNNING`（`0x88890010`） | 严格先执行 `teardown_endpoint()` 释放全部旧 COM 接口（`IAudioRenderClient` / `IAudioClient` / `IMMDevice` / `IMMDeviceEnumerator`）与事件句柄，再进入 `recover_and_start()` 按 `{50ms, 150ms, 300ms}` 有界退避最多重试 3 次重枚举默认渲染端点并启动（期间通过 `control_event_` 响应 `stop`/`close` 立即中断）；全部失败或连续 5 次不可恢复错误时彻底清理并退出活跃态，防止音频线程空转。 |
| **Linux ALSA 音频输出**<br>`platform/linux/alsa_audio_output.cpp` | `-EPIPE`（欠载 XRUN）、`-ESTRPIPE`（系统休眠挂起）、`-ENODEV` / `-EBADFD`（设备热拔除或句柄失效） | `-EPIPE` 调用 `snd_pcm_prepare` 恢复继续写入（单周期上限 8 次）；`-ESTRPIPE` 通过 `recover_suspend()` 有界轮询 `snd_pcm_resume`（最多 50 次 × 10ms，可被 `stop()` 经 `sleep_cv_` 中断），返回 `-ENOSYS` 或失败时回落 `snd_pcm_prepare`；`-ENODEV` / `-EBADFD`（或连续 3 次致命错误）关闭旧句柄并由 `reopen_pcm_bounded()` 按 `{50ms, 150ms, 300ms}` 有界退避重开（自动兼容 `FLOAT_LE` / `S16_LE` 降级与预分配缓冲），失败后干净退出音频线程以便上层切回静音墙钟。 |
