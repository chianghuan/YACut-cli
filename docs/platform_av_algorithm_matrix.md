# 音视频剪辑算法能力：平台与开源许可矩阵

> 状态：调研基线（2026-12，已同步 Windows / macOS / Linux / iOS 15+ / Android 8.0+ 平台落地现状）  
> 关联文档：[跨平台硬件加速架构](platform_acceleration.md) · [生命周期与恢复设计](lifecycle_and_recovery_design.md) · [外部算法插件](external_plugin_design.md) · [高级色彩能力](advanced_color_grading_design.md) · [字幕与字体](subtitle_and_font_design.md) · [格式与合规矩阵](media_format_support_matrix.md)

本文档系统梳理视频剪辑场景下的核心音视频算法能力，对比 **各操作系统平台原生框架** 与 **跨平台开源库/模型** 的能力覆盖、硬件加速路径与开源许可合规边界，为 YACut 商用版（零 GPL/AGPL 污染）与外部插件选型提供依据。

---

## 1. 许可分级红线（YACut 合规基准）

| 标记 | 许可类型 | 闭源商用 SDK / 静态分发态度 | 说明 |
|---|---|---|---|
| ✅ **绿灯** | MIT / BSD-2 / BSD-3 / Apache-2.0 / zlib / 平台系统 SDK | **可直接集成** | 需按要求保留版权声明与 NOTICE（系统 SDK 限对应平台使用） |
| 🟡 **黄灯** | LGPL-2.1 / LGPL-3.0 | **仅限动态链接**（或独立进程/插件） | 须允许终端用户替换动态库；iOS 15+ 端通过动态 `YACut.framework`（`mh_dylib`）、Android 8.0+ 端通过 `:yacut-sdk` AAR（`libyacut_jni.so`，`arm64-v8a` 16KB 页对齐）集成纯 LGPL 精简版 FFmpeg 7.1.1（`--disable-gpl --disable-nonfree`，关闭 `YACUT_ALLOW_GPL_CODECS`），杜绝静态分发 GPL 组件 |
| 🔴 **红灯** | GPL-2.0 / GPL-3.0 / AGPL-3.0 / CC-BY-NC | **严禁进入闭源商用核心** | 仅可用于独立商业授权采购，或由外部用户自行以插件形式加载 |

> [!WARNING]
> **AI 模型“代码与权重双许可”陷阱**：许多开源 AI 项目的**推理代码为 MIT/Apache-2.0**，但**预训练权重为 CC-BY-NC（禁止商用）或 RAIL 限制许可**（如 RMBG-1.4、部分 Piper 语音模型）。集成任何 AI 算法前必须同时核验代码仓 LICENSE 与权重卡（Model Card）LICENSE。

---

## 2. 平台原生音视频算法能力矩阵

各主流平台已将大量高频视觉/音频 AI 与 DSP 算法下沉为系统级框架，**零额外安装包体积、原生调用 NPU/ANE/GPU、且在对应平台免费商用**：

| 算法能力 | macOS / iOS (Apple) | Windows | Linux | Android | HarmonyOS NEXT |
|---|---|---|---|---|---|
| **人像/主体抠像** | **Vision** (`VNGeneratePersonSegmentationRequest`, `VNGenerateForegroundInstanceMaskRequest`) · ANE/GPU | **Windows Studio Effects** (摄像头受限) / 无通用离线系统 API，需 **DirectML + ONNX** | 无系统原生，需 **ONNX / ncnn / TensorRT** | **ML Kit Subject Segmentation** (Play 服务/内置) / LiteRT | **Core Vision Kit** (主体分割) · NPU |
| **人脸/人体/手势检测** | **Vision** (`VNDetectFaceRectangles/Landmarks`, `VNDetectHumanBodyPose`) | **WinML / DirectML** (自带模型需外配) | OpenCV / ONNX / MediaPipe | **ML Kit** (Face/Pose) | **Core Vision Kit** (人脸/骨骼) |
| **目标跟踪 / 稳像配准** | **Vision** (`VNTrackObjectRequest`, `VNTranslationalImageRegistrationRequest`) | 无系统原生，需 OpenCV / GPU 光流 | OpenCV / GPU 光流 | ML Kit Object Tracking / OpenCV | Core Vision Kit / OpenCV |
| **OCR 文字识别** | **Vision** (`VNRecognizeTextRequest`，含高精度中英文) | **Windows.Media.Ocr** (`OcrEngine`) | Tesseract / PaddleOCR (ONNX) | ML Kit Text Recognition | Core Vision Kit (通用文字识别) |
| **色彩/直方图/基础滤镜** | **CoreImage** (`CIAreaHistogram`, `CIColorCube`, `CIHighlightShadowAdjust`) + **vImage** | **Direct2D Effects** (`D2D1Histogram`, `D2D1ChromaKey`, `D2D1ColorMatrix`) | Vulkan Compute / OpenCV / OCIO | RenderEffect / Vulkan Compute | Effect Kit / Vulkan |
| **语音降噪 / 人声隔离** | **AudioUnit** (`kAudioUnitSubType_VoiceProcessingIO`, `AUSoundIsolation` macOS 13+) | **WASAPI Audio Effects** / Windows Voice Clarity (部分硬件) | PipeWire filter-chain (RNNoise) | `AcousticEchoCanceler` / `NoiseSuppressor` (偏通话) | Audio Kit (通话降噪偏实时) |
| **语音识别 (STT)** | **Speech** (`SFSpeechRecognizer`, 支持离线端侧) | `Windows.Media.SpeechRecognition` (精度有限，推荐本地模型) | 无系统原生，需 whisper.cpp / sherpa-onnx | `SpeechRecognizer` (强依赖 GMS/联网) | Core Speech Kit (ASR) |
| **语音合成 (TTS)** | **AVSpeechSynthesizer** (Personal Voice / 神经语音) | `Windows.Media.SpeechSynthesis` (SAPI/OneCore) | 无系统原生，需 Piper / Kokoro | `TextToSpeech` | Core Speech Kit (TTS) |
| **向量/DSP 加速** | **Accelerate (`vDSP` / `BNNS`)** | AVX2/AVX-512 / DirectML | AVX2 / NEON / OpenBLAS | NEON / NNAPI | NEON / MindSpore Lite |
| **许可与分发约束** | ✅ 系统框架，仅限 Apple 平台 | ✅ WinSDK 系统 API，仅限 Windows | ✅ 视具体开源依赖而定 | 🟡 ML Kit 含 Google 闭源条款；LiteRT 为 Apache-2.0 | ✅ 仅限 HarmonyOS |

### 2.1 YACut 平台原生媒体管线现状与运行时恢复基线

除上表所列高层 AI / DSP 能力外，YACut 引擎在各目标平台上已落地的底层硬编解码、GPU 渲染与音频输出后端及故障自愈基线如下（完整架构详见 [跨平台硬件加速架构](platform_acceleration.md) 与 [生命周期与恢复设计](lifecycle_and_recovery_design.md)）：

| 平台 | 已落地核心媒体后端 | 关键运行时容错与自愈能力 |
| --- | --- | --- |
| **iOS 15+**（已落地） | 纯 LGPL 精简版 FFmpeg（`avformat`/`avcodec`/`swresample`/`avutil`）、Metal 零回读上屏（`IosVideoSurface` + `MetalLayerPresenter`，iOS 16+ 支持 HDR EDR）、VideoToolbox 8/10-bit 编解码、`ImageIO`、`AudioQueue`（3×20ms + 软膝限幅） | • **VideoToolbox**：捕获 `kVTInvalidSessionErr`（`-12903`）/ `kVTVideoDecoderMalfunctionErr`（`-12911`）/ `kVTVideoEncoderMalfunctionErr`（`-12912`）→ 拆除失效会话返回 `ErrorCode::session_invalidated`，解码侧先原地重建硬件会话从最近关键帧追帧、失败自动降级 FFmpeg 软解。<br>• **AudioQueue**：监听 `AVAudioSessionMediaServicesWereResetNotification` 重建会话与队列并带 5ms 淡入无缝续播；监听 `AVAudioSessionRouteChangeNotification`（`OldDeviceUnavailable` / 采样率变化）刷新延迟并唤醒/重建队列。 |
| **macOS**（已落地） | Metal 零回读 + EDR HDR、`VideoToolbox` 8/10-bit 编解码、`ImageIO`、`CoreAudio` / `AudioQueue` | • 复用上述 Apple **VideoToolbox** `-12903` / `-12911` / `-12912` 会话失效恢复与 Metal `trim_caches()`。<br>• **CoreAudio**：监听 `kAudioHardwarePropertyDefaultOutputDevice` 实时刷新延迟；休眠唤醒或热插拔导致启动失败时自动原地重建 `AudioQueue` 重试。 |
| **Windows**（已落地） | Vulkan 渲染 + Win32 SwapChain（SDR/HDR10/scRGB）、D3D11VA 硬解 + `FFmpegHwVideoEncoder` 硬编、WIC、WASAPI | • **WASAPI**：遇到 `AUDCLNT_E_DEVICE_INVALIDATED` / `AUDCLNT_E_SERVICE_NOT_RUNNING` 时严格先拆除旧 COM 接口与句柄，再按 `{50ms, 150ms, 300ms}` 有界退避最多 3 次重开默认端点（可被 `stop`/`close` 中断），全败时干净退出活跃态防止空转。 |
| **Linux**（已落地） | 无头 Vulkan + CPU 兜底、NVDEC/VA-API/V4L2 M2M 硬编解码、ALSA（动态加载 `libasound` 兼容 PipeWire/PulseAudio） | • **ALSA**：`-EPIPE` 调 `snd_pcm_prepare` 恢复；`-ESTRPIPE` 有界轮询 `snd_pcm_resume`（失败回落 `snd_pcm_prepare`）；`-ENODEV` / `-EBADFD` 关闭旧句柄并按 `{50ms, 150ms, 300ms}` 有界退避重开，全败时干净退出音频线程。 |
| **Android 8.0+ / API 26+**（已落地） | 纯 LGPL 精简版 FFmpeg 7.1.1（`avformat`/`avcodec`/`swresample`/`avutil`，`YACUT_ALLOW_GPL_CODECS=OFF`）、Vulkan 零回读上屏（`AndroidVideoSurface` + `VK_KHR_android_surface` + Post-ODT 字幕叠层，无 Vulkan 自动回落 `ANativeWindow_lock` RGBA8）、`AMediaCodec` 硬件解码（H.264/HEVC/VP9/AV1）与硬件编码（H.264/HEVC 8-bit）、`AAudio`（Float32 优先 / `PCM_I16` 降级 + 软膝限幅）、`:yacut-sdk` Kotlin/JNI AAR（NDK `28.2.13676358`、CMake `3.31.6`、`minSdk=26`/`compileSdk=35`、16KB 页对齐，含 `YACutPerfMetric` 与 `render.*`/`audio.*` 节点指标）与 `:app` Jetpack Compose 预览 App；`AHardwareBuffer` 外部纹理零拷贝与 `AImageDecoder` 为后续规划 | • **`AMediaCodec`**：捕获 `AMEDIACODEC_ERROR_RECLAIMED` / `AMEDIACODEC_ERROR_INSUFFICIENT_RESOURCE` 等运行期致命错误 → 拆除损坏会话返回 `ErrorCode::session_invalidated`，解码侧走 1× 硬件原地重建 + 关键帧追帧，失败自动降级纯 LGPL FFmpeg 软解。<br>• **`AAudio`**：`error_callback` 捕获 `AAUDIO_ERROR_DISCONNECTED` 后唤醒独立恢复线程（不在回调内 `close`）按 `{50ms, 150ms, 300ms}` 有界退避重建并带 5ms 淡入续播，全败交由墙钟静音降级。<br>• **`AndroidVideoSurface`**：`replace_window()` / `detach_window()` 同步持有 `submit_mutex` 排空在途提交杜绝 `surfaceDestroyed` UAF；透传 `surface_lost` / `device_lost` 驱动热重建。 |
| **HarmonyOS NEXT**（规划） | 预留目录（`platform/ohos/`，计划复用 Vulkan 渲染层，接入 AVCodec Kit / Image Kit / OHAudio / `OH_NativeBuffer`） | 沿用统一 `ErrorCode::session_invalidated` / `surface_lost` / `device_lost` 契约与 `RuntimeEvent` 恢复机制。 |

---

## 3. 跨平台算法能力与开源库/模型许可矩阵

当需要**跨平台一致性**（桌面导出与预览完全同源、无头 Linux 服务器批量渲染）时，推荐以下开源方案：

### 3.1 视频与视觉算法

| 能力领域 | 候选库 / 模型 | 许可状态 | 硬件加速路径 | 适用评估与选型建议 |
|---|---|---|---|---|
| **色度抠像 (Chroma Key)** | **自研 GPU Shader** (YCbCr/Lab + Despill) | ✅ 自有 | Vulkan / Metal / CPU | **首选**：零外部依赖，直接接入线性预乘管线 |
| | FFmpeg `chromakey` / `colorkey` | 🟡 LGPL-2.1 | CPU | 仅适合作为纯 CPU 兜底或参考实现 |
| **AI 人像/通用抠像** | **BiRefNet** / **MODNet** (ONNX) | ✅ MIT / Apache-2.0 | ONNX Runtime (DML/CoreML/CUDA) | **商用首选**：精度高，代码与权重均允许商用 |
| | **MediaPipe Selfie Segmentation** | ✅ Apache-2.0 | LiteRT / GPU / CPU | **轻量实时首选**：适合预览与移动端 |
| | **SAM 2** (交互式分割跟踪) | ✅ Apache-2.0 | ONNX / CUDA / CoreML | 适合高阶点击选区抠像（显存占用较高） |
| | **Robust Video Matting (RVM)** | 🔴 **GPL-3.0** | ONNX / CUDA | ⚠️ **商用红灯**：除非另购商业授权或外部插件加载 |
| | **RMBG-1.4** | 🔴 **CC-BY-NC** | ONNX | ⚠️ **商用红灯**：权重禁止商用 |
| **运动跟踪 / 光流** | **OpenCV** (`tracking` CSRT/KCF, `optflow` DIS/Farneback, `calib3d`) | ✅ Apache-2.0 | CPU / OpenCL / CUDA | **首选**：成熟稳定，注意仅链接主仓（避开 `opencv_contrib` 中非免费专利算法如旧版 SIFT/SURF，4.4+ SIFT 已解禁） |
| **视频稳像 (Stabilization)** | **OpenCV 特征点 + 仿射/单应性平滑** | ✅ Apache-2.0 | CPU / GPU | **商用首选**：可完全自主控制裁剪比例与边界填充 |
| | **vid.stab** (`ffmpeg libvidstab`) | 🔴 **GPL-2.0** | CPU | ⚠️ **商用红灯**：不可静态编入闭源商用版 |
| **高阶调色 / LUT / 直方图** | **OpenColorIO (OCIO v2)** | ✅ BSD-3 | GPU / CPU | **已集成**：ACES 2.0 与 `.cube` 3D LUT 工业标准 |
| | **自研 Oklab 直方图匹配 / 2-Pass 分析** | ✅ 自有 | GPU / CPU | **首选**：见 [高级色彩能力设计](advanced_color_grading_design.md) |
| **局部去雾 / CLAHE / 超分** | **OpenCV CLAHE** / 自研双边网格 | ✅ Apache-2.0 / 自有 | CPU / GPU | 轻量可控，配合时间平滑防闪烁 |
| | **Real-ESRGAN / SwinIR** (ONNX/ncnn) | ✅ BSD-3 / Apache-2.0 | ncnn (Vulkan) / ONNX | 超分/画质修复效果好，商用前核验具体权重仓许可 |
| **镜头切分 (Scene Cut)** | **自研帧差 + 感知直方图突变检测** | ✅ 自有 | CPU / GPU | 极快，适合作为 2-Pass 调色与自动剪辑基础设施 |
| | **TransNetV2** (ONNX) | ✅ MIT | ONNX / CPU / GPU | 渐隐/叠化转场切镜识别率远高于传统阈值法 |

### 3.2 音频与语音算法

| 能力领域 | 候选库 / 模型 | 许可状态 | 适用评估与选型建议 |
|---|---|---|---|
| **语音降噪 (Denoise)** | **DeepFilterNet** (Rust/C API/ONNX) | ✅ MIT / Apache-2.0 | **高质量首选**：48kHz 全频带降噪，效果远超传统谱减法 |
| | **RNNoise** | ✅ BSD-3 | **极轻量首选**：单核 CPU 毫秒级，适合实时预览 |
| | **WebRTC Audio Processing (APM)** | ✅ BSD-3 | 成熟稳定，含 AEC / NS / AGC / VAD |
| **人声/伴奏分离 (Stem Separation)** | **Demucs (htdemucs)** / **MDX-Net** (ONNX) | ✅ MIT | **商用首选**：音乐与人声分离业界标杆，适合离线导出或外部插件 |
| **变速不变调 (Time-Stretch / Pitch)** | **Signalsmith Stretch (+ Linear)** | ✅ MIT | **已集成**（替代自研 WSOLA）：C++ 头文件库，商业友好，支持 `0.1x–8.0x` 保音高变速（`> 8.0x` 自动静音）与实时（`presetCheaper`）/ 导出（`presetDefault`）双质量预设，音质接近专业相位声码器 |
| | **SoundTouch** | 🟡 LGPL-2.1 | 需动态链接 |
| | **RubberBand** | 🔴 **GPL-2.0** | ⚠️ **商用红灯**：闭源商用需购买商业许可 |
| **响度与动态处理 (LUFS / Limiter / Ducking)** | **自研 BS.1770-4 + 4× True Peak + 侧链闪避** | ✅ 自有 | **已集成/演进中**：完全可控，零许可负担 |
| | **libebur128** | ✅ MIT | 轻量参考实现 |
| **语音识别 (STT / 词级时间戳)** | **whisper.cpp** | ✅ MIT | **首选**：纯 C/C++，支持 Metal / Vulkan / CUDA，原生输出词级时间戳（接字幕管线） |
| | **sherpa-onnx** (SenseVoice / Paraformer) | ✅ Apache-2.0 | **中文识别首选**：中英混排与标点精度极佳，端侧极速 |
| **语音合成 (TTS)** | **Kokoro-82M** (ONNX) | ✅ Apache-2.0 | 轻量高质量，代码与权重均 Apache-2.0 |
| | **Piper TTS** | 🟡 MIT 代码 / 权重不一 | ⚠️ 务必逐个核验音色模型权重许可（部分为 CC-BY-NC） |
| **节拍 / 音乐结构分析 (Beat / Onset)** | **自研能量/频谱通量 (Spectral Flux)** | ✅ 自有 | 轻量卡点剪辑首选，零许可风险 |
| | **Essentia** / **Aubio** | 🔴 **AGPL-3.0 / GPL-3.0** | ⚠️ **商用红灯**：严禁引入商用闭源构建 |

### 3.3 跨平台 AI 推理运行时（承接外部插件）

| 推理框架 | 许可状态 | 覆盖后端 | 定位建议 |
|---|---|---|---|
| **ONNX Runtime** | ✅ MIT | CPU / CUDA / TensorRT / DirectML / CoreML / OpenVINO / NNAPI | **桌面与服务端统一推理底座首选** |
| **ncnn** | ✅ BSD-3 | CPU (NEON/AVX) / **Vulkan Compute** | **极轻量、零依赖、与 YACut Vulkan 管线天然同源**，适合超分/抠像/移动端 |
| **LiteRT (TFLite)** | ✅ Apache-2.0 | CPU / GPU / NNAPI / CoreML | Android 与轻量级视觉模型首选 |
| **MNN** | ✅ Apache-2.0 | CPU / Metal / Vulkan / OpenCL | 跨端体积与推理速度均衡 |

---

## 4. YACut 分层集成建议

为避免 SDK 体积膨胀、保持商用构建零 GPL 污染，同时发挥各平台硬件红利，建议采用**三层落地架构**：

1. **核心内建层（MIT/BSD/Apache/自有，随 `YACut::yacut` 交付）**
   - 确定性强、体积小、跨平台必须像素级一致的基础算法：Chroma Key、Levels/曲线、Oklab 静态 Shot Match、Scene Cut 检测、Signalsmith Stretch、BS.1770-4 / Audio Ducking。
2. **平台原生加速后端（可选编译，零模型体积）**
   - 在对应平台通过统一抽象优先调用系统能力：macOS/iOS 走 **Apple Vision + CoreImage + AUSoundIsolation + vDSP**；Android/HarmonyOS 走 **ML Kit / Core Vision Kit**；Windows 结合 **DirectML**。
3. **外部算法插件层（[外部算法插件设计](external_plugin_design.md)）**
   - 所有重型 AI 模型（BiRefNet/SAM2 抠像、DeepFilterNet 降噪、Demucs 人声分离、Real-ESRGAN 超分、whisper.cpp/sherpa-onnx 语音）以及**业务方自研或商业授权的 GPL/专有算法**，统一通过 `BackendRegistry` 注册为 `video_processor` / `audio_processor` 插件接入 `RenderPlan` 与 `AudioPipeline`，彻底解耦核心 SDK 与模型/许可边界。
