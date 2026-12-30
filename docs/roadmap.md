# YACut.CLI 演进路线图：Agent-Native 音视频与特效引擎

> **愿景**：打造一套 **视频 + 音频 + 特效** 三位一体的 **Agent-Native 跨平台 NLE 引擎与 CLI 工具链**——不仅让 AI Agent 能看、能听、能编排剪辑和导出成片，还能基于用户素材自主创作、校验并生产可跨端复用的特效与转场资产。
>
> **基线日期**：2026-12-31（严格对照当前仓库真实源码 `41f8010` 与实测结果维护；下一阶段高优工作重点见 [next_priorities.md](next_priorities.md)，`.yafx` 特效包 Phase 1–5 验收进展见 [effect_package_design.md](effect_package_design.md)，文字与字幕架构见 [subtitle_and_font_design.md](subtitle_and_font_design.md)，跨平台生命周期恢复与断点续导见 [lifecycle_and_recovery_design.md](lifecycle_and_recovery_design.md)，iOS 15+ 工程与 SDK 见 [proj/iOS/README.md](../proj/iOS/README.md)，Android 8.0+ 工程与 SDK 见 [proj/Android/README.md](../proj/Android/README.md)，全平台格式与合规矩阵见 [media_format_support_matrix.md](media_format_support_matrix.md)）
>
> **🔥 当前最紧迫目标（#1 Top Priority）**：发布 **跨平台预编译 Beta 版本**（GitHub Releases / Homebrew / Scoop）并打通外部用户端到端可用性闭环（详见 [next_priorities.md](next_priorities.md) P0-1）。

---

## 1. 架构与产品定位判断

这条路线具备极高的工程内聚度与差异化优势：

1. **底座先行，确保真实素材与专业色彩绝对可靠**：引擎核心已率先打通展示方向纠偏、10-bit HDR（PQ/HLG + BT.2390）、ACES 2.0 / OpenColorIO v2、桌面与嵌入式 Linux 硬件编解码、透明 Alpha 视频导出与性能基准回归体系，确保即将交付的 CLI 面对真实手机/相机/专业后期素材不翻车。
2. **底座与无头 `yacut-cli` MVP 均已就绪**：引擎核心已提供 `probe_media`、抽帧/网格拼图/关键帧扫描、`extract_audio`、声明式草稿加载、多轨剪辑、多格式离线导出、Workflow/Export Preset 与 `analyze_media_audio`，并已封装为独立的跨平台 `yacut` 无头 CLI 与 Draft v1 字段级校验器，让 AI Agent 跑通完整的“感知 → 编排 → 预检 → 视觉/听觉自检 → 导出”闭环。
3. **把特效做成「独立渲染组件 + 特效生产 CLI」**：以声明式渲染图 JSON + 轻量脚本 + 多目标 Shader（Fat Bundle / SPIR-V / MSL / GLES3）为契约，让 AI Agent 能够根据用户素材**生成 → 编译校验 → 渲染预览图自检 → 迭代修正 → 打包发布**特效与转场，形成持续增长的资产飞轮。
4. **音视频与特效统一在 Agent-Native 协议之下**：所有 CLI 子命令统一采用结构化 `--json` / JSON Lines 输出、字段级校验错误码与无头视觉/听觉反馈（Contact Sheet / 波形峰值 / LUFS 响度 / 静音段），天然适配大模型工具调用。

---

## 2. ✅ 现有能力盘点（2026-12-31 Real Baseline）

截至 2026-12-31，引擎底层骨架、色彩科学底座、桌面与嵌入式 Linux / iOS 15+ / Android 8.0+ 硬件加速管线（鸿蒙 OHOS 置为 **Pending**）、统一三段式草稿与泛型关键帧、`.yafx` 动态特效/转场与内置运行期 Shader 编译器（`glslang + SPIRV-Cross` + `yacut effect check/pack`）、`MaskApplyOp` 跨轨蒙版/引导轨/调节层与 Lua 5.4/Skia `graphic` 程序化矢量生成器、文字与字幕引擎（Phase 1A/1B）、`inspect-video` / `audio analyze --beats` / `audio at` Agent 诊断工具链、跨平台生命周期与硬件资源恢复（Phase 1–4）、分段断点无损续导（含规范化整份草稿指纹校验）、内置 Review Deck 审片台与三仓 Agent 生态及基准回归体系均已落地并合入 `master`（详见 [engine_smoke_stress_report.md](engine_smoke_stress_report.md)、[effect_package_design.md](effect_package_design.md)、[subtitle_and_font_design.md](subtitle_and_font_design.md)、[lifecycle_and_recovery_design.md](lifecycle_and_recovery_design.md) 与 [media_format_support_matrix.md](media_format_support_matrix.md)）：

- **✅ 核心运行时与多轨架构**：
  - C++20 无栈协程（`Task` / `when_all`）、分层执行器（通用线程池、轨道独立 Strand、独立音频线程池 `audio_pool`、预热线程池 `prewarm_pool`、`TimerExecutor`）、`TokenAdmission` 背压、`EpochSource` / `CancelView` 代次全链路毫秒级取消与超时后台安全回收。
  - `YACutEditor` 统一承载 `player()` / `exporter()` / `grabber()` 三个稳定门面，支持 `retarget` 原位热复用与 `clone()` 并发；有理数帧率 `core::RationalFps` 全链路贯通；每帧声明式微计算图 `RenderPlan` IR 与 `render_plan_executor` / `RenderNodeEvaluator`（详见 [render_plan_architecture.md](render_plan_architecture.md)）。
  - 硬件主时钟 AV Sync（含声卡/蓝牙延迟扣除与无声卡静音降级）、`KeyframeIndex` 同 GOP 正向免 Seek/Flush 续解、连续 Scrub 双向解码窗口（详见 [scrub.md](scrub.md)）。
- **✅ 解封装、全格式编解码与矢量/动图生态**：
  - 展示方向自动纠偏（Display Matrix 90°/180°/270°、镜像翻转、SAR 归一化与 `rotate` 兜底，详见 [display_orientation_design.md](display_orientation_design.md)）；Edit List `AV_PKT_FLAG_DISCARD`、音频 priming `SKIP_SAMPLES`、`attached_pic` 过滤；Dolby Vision Profile 8.x 基底层兼容与 Profile 5 显式拦截。
  - 全格式视频解码（H.264 / HEVC 8&10-bit / AV1 / VP9 含 Alpha / VP8 / ProRes 422·4444 Alpha / MJPEG / MPEG-4·2 / WMV·VC-1 / 动图 GIF·APNG·Animated WebP / 观察性 VVC）与 16 种核心 8/10-bit 像素格式 + 12/16-bit 零 `libswscale` 归一化。
  - 静态图与矢量动效：WIC / ImageIO / FFmpeg + 无头纯 C++ ICC v2/v4 + 10-bit HEIC/AVIF 主图挑选 + **SVG 与 Lottie 矢量动效（均由内置 MIT ThorVG v1.0.0 解码）**；图片抽帧编码支持 **PNG / JPEG / WebP（含 Alpha，`libwebp` + 内置 `VP8L`）/ BMP / YUV420P**。
  - 音频编解码与混音：Windows MF / Apple AudioToolbox 原生编解码 + FFmpeg 软解/软编（AAC / MP3 / PCM·WAV / FLAC / Opus / ALAC / Vorbis / AC-3 / E-AC-3 / DTS / WMA / AMR）、坏音轨平滑静音降级、`core::ChannelLayout` + ITU-R BS.775 下混、`AudioMixer` C1 Soft Limiter / 可选 4× 过采样 `TruePeakLimiter`、零依赖纯 C++20 WSOLA 变速不变调（`TimeStretcher` + `clip.preserve_pitch`），以及 ITU-R BS.1770-4 响度计量（`LoudnessMeter`）与两遍离线响度归一化导出（`target_lufs` / `true_peak_limit_dbtp`）。
- **✅ 专业色彩管理与 GPU 渲染管线**：
  - 跨 Metal / Vulkan / CPU 色彩数学单一事实源（`color_math.hpp`：编译期 `constexpr` YUV↔RGB、Bradford CAT 色域矩阵、sRGB/BT.709/PQ/HLG/ACEScct 传递函数、**ITU-R BT.2390 HDR→SDR 色调映射**）。
  - 线性预乘 Alpha 工作空间（桌面默认 `RGBA16F`，移动端默认 8-bit 可配 `WorkingPrecision`）与工程级 `WorkingColorSpace`（`bt709_sdr` / `display_p3` / `bt2020_hdr` 线性 HDR 直通 / **`aces_cg`** 强制 `RGBA16F` AP1 线性管线）。
  - **ACES 2.0 + 桌面端 OpenColorIO v2**（内置 ACES 2.0 Studio/CG 配置、外部 `.ocio`、Look 与 `.cube` 3D LUT + ACEScct Log Shaper 65³ 3D LUT，支持 Metal `texture3d` / Vulkan `sampler3D` / CPU 兜底；移动端自动走轻量内置 `BuiltinColorBackend`）。
  - **10-bit HDR 监视器直通预览**（macOS Metal EDR `RGBA16Float` / Windows·Linux Vulkan HDR10 ST.2084·scRGB SwapChain）与 Windows 显示器 ICC Profile 3D LUT。
- **✅ 跨平台硬件加速与离线导出（详见 [export.md](export.md) 与 [video_encoding_plan.md](video_encoding_plan.md)）**：
  - **macOS**：Metal GPU 色转/合成/65³ LUT 回读、VideoToolbox 8/10-bit 硬解与硬编、`CVMetalTextureCache` 零拷贝导入、**`Metal → IOSurface → VideoToolbox` 零拷贝直通导出**、AudioToolbox、ImageIO、CoreAudio。
  - **Windows**：Vulkan GPU 色转/合成与 `NV12`/`P010`/`BGRA8` 回读、D3D11VA 8/10-bit 硬解（含 `VK_KHR_external_memory_win32` + `SharedD3D11TexturePool` 外部显存零拷贝）、NVENC/QSV/AMF/MF 硬编、MF 音频、WIC、WASAPI。
  - **Linux（桌面 + 嵌入式）**：Vulkan GPU、NVDEC / VA-API（含 `VK_EXT_external_memory_dma_buf`）/ V4L2 M2M 硬解、NVENC / VA-API / V4L2 M2M 硬编、ALSA/PipeWire 动态加载音频输出与无声卡静音降级；Ubuntu 24.04 无头单元/冒烟/Sanitizers/Fuzz 已验证通过，仅余物理 Linux GPU/VA-API/NVDEC/V4L2/ALSA 实机回归与性能基准。
  - **多格式导出与感知 API / `yacut-cli`**：`YACUT_ALLOW_GPL_CODECS` 许可分流软编（商业闭源走 `SVT-AV1` / `OpenH264` / `libvpx-vp9` / `prores_ks`）；支持 MP4/MOV/MKV/WebM/M4A/MP3/WAV（44B & 68B）、10-bit HDR10/HLG + `mdcv`/`clli` 写盘、**带 Alpha 透明视频导出**（ProRes 4444/XQ、WebM/MKV VP9 Alpha、macOS HEVC Alpha `'muxa'`）、原子 `.part` 落盘；提供 C++ API 层的 `probe_media`、`YACutGrabber`、`MediaGrabber`、`extract_audio`、`analyze_media_audio`、`draft::validate_draft_json` 以及独立无头命令行工具 `yacut`（`apps/yacut_cli`，含 `yacut doctor` / `--version` 运维自检）。
  - **文字与字幕引擎（Phase 1A / 1B 已合入 `master`，详见 [subtitle_and_font_design.md](subtitle_and_font_design.md)）**：静态内置商用合规字体排版栈（FreeType 2 + HarfBuzz + SheenBidi + libunibreak + ThorVG COLRv1），支持轨道文字 `TextRenderOp`（`native_size`、片段级 `x`/`y`/`scale`/`rotation`/`opacity` 关键帧、富文本 `spans[]`、逐字动效 `animators[]`、局部 `[start, end)` 与整段 `.yafx` 叠加）及 Post-ODT 显示光字幕叠加、SRT/WebVTT/ASS/ASR JSON 解析序列化、字体版权静态校验与 `burn_in`/`soft_mux`/`none` + `sidecar` 导出。
  - **跨平台生命周期恢复（Phase 1–4）与分段断点无损续导（详见 [lifecycle_and_recovery_design.md](lifecycle_and_recovery_design.md)）**：已落地 L1–L4 四级渐进恢复模型（`ErrorCode::{session_invalidated, surface_lost, device_lost}`、`YACutEditor::{suspend, resume_player, replace_surface, trim_memory}`、VideoToolbox `kVTInvalidSessionErr`、Android `AMediaCodec` `AMEDIACODEC_ERROR_RECLAIMED` 与 iOS/Android/macOS/Windows/Linux 音频及 Swapchain/Surface 自愈）；`YACutExporter::{pause_and_checkpoint, start_from_checkpoint, discard_checkpoint}` 实现 GOP 边界分段封口、`ExportCheckpoint` JSON 持久化、基于规范化整份 `DraftDocument`（`serialize_draft(doc, -1)`）与外部资产元数据（size + mtime）的 SHA-256 指纹校验、无损 PCM 中间件单次 AAC 拼接与 2-Pass LUFS 缓存。
  - **iOS 15+ 原生平台、模块化 SDK 与 Preview App（详见 [proj/iOS/README.md](../proj/iOS/README.md)）**：已落地 `src/yacut/platform/ios/`（`IosVideoSurface` / `IosAudioOutput` + 复用 `platform/apple/` Metal/VideoToolbox/AudioToolbox/ImageIO）、`proj/iOS/YACut.xcworkspace`、模块化 ObjC/Swift `YACut.framework`（支持 `import YACut` 与 `build_xcframework.sh` 双切片打包）及纯 Swift `YACutPreview` App（含生命周期挂起恢复、退后台 `beginBackgroundTask` 断点续导与 `render.*`/`audio.*` + `YACutPerfMetric` 性能监控）。
  - **Android 8.0+ 原生平台、Kotlin/JNI SDK 与 Compose Preview App（Phase 4 已完成，详见 [proj/Android/README.md](../proj/Android/README.md)）**：已落地 `src/yacut/platform/android/`（`AndroidVideoSurface` `VK_KHR_android_surface` 零回读 Vulkan + `ANativeWindow_lock` CPU 回退、`AAudioOutput` 低延迟音频与断连自愈、`MediaCodecVideoDecoder`/`MediaCodecVideoEncoder` 及纯 LGPL FFmpeg 自动回落）、`proj/Android/`（`:yacut-sdk` Kotlin/JNI AAR + `:app` Jetpack Compose Preview App，`minSdk=26`、`compileSdk=35`、`arm64-v8a` 16KB 页对齐，含 `render.*`/`audio.*` + `YACutPerfMetric` 性能 HUD、Surface 同步解绑与断点续导）及 `scripts/android/build-ffmpeg-android.sh`（纯 LGPL FFmpeg 7.1.1 交叉编译）。
  - **C++20 SDK、多编译器质量门禁与 Sanitizer/Fuzz 体系**：已落地单目标 `YACut::yacut` SDK（统一 `YACUT_API` 导出宏 + `FILE_SET HEADERS` 传递头文件闭环 + `find_package(YACut CONFIG REQUIRED)` 安装包）、MSVC `/W4 /WX` 零告警编译、`clang-tidy-diff.py` 增量静态检查、`jscpd-check.py` 重复度双门禁、10 档 CMake 预设（含 `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`）+ 6 个 Fuzz 目标 + `tests/lsan.supp` / `tests/tsan.supp` 抑制基线，以及发版预设 `YACUT_RELEASE_ASSERT_OCIO=ON` 强制校验。
  - **YACut Review Deck 与三件套 Agent 生态（✅ 已落地）**：内置 `yacut preview-server`（零三方网络依赖回环 HTTP + RFC 6455 WS、GPU 离屏编码 `YCFR` 帧流、原生声卡主时钟、`ThumbnailService` + `MediaGrabber` L1 内存 LRU / L2 磁盘缩略图缓存、`GET /api/waveform` 真实音频波形峰值缓存、WS `get_clip_bounds` 归一化 OBB 几何查询、轨道 `guide`/`matte` 时间轴元数据、后台离线导出与 `ExportRunner`、实时预览分辨率/帧率切换、20s 休眠释 GPU/60m 链接保活重连自动唤醒、`agent_status` 实时事件广播）与 `yacut preview open / notes / clear-notes / status / stop`（支持 `--open-browser`）；配套 MIT 许可 [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)（单文件 Web 审片壳：多轨缩略图与真实音频波形时间轴含悬停 OBB 选框/轨道蒙版与引导轨标识/可调高度/10ms 缩放/点击片段·特效·转场批注、零按钮画布点选/闭合划圈/画框手势、15 语种 i18n 含区域平台预设与 RTL、离线导出弹窗含一级 120fps 选项及 ProRes 默认 SRT 旁挂、音量控制、画布工具预留槽位、三阶段状态条、14 平台纯 CLI 零 MCP Skill 含 `scripts/check-skills.mjs` 0 错 0 警门禁与 `194.9 → 138.63 KiB` 瘦身 + Antigravity 原生 `aux_pane` MCP App）与 [`YACut-craft`](https://github.com/chianghuan/YACut-craft)（剪辑审美护栏、快慢分流导演 SOP 与 6 套行业模板上游源仓，内置合入 `YACut-plugin` `references/craft/` 一体化分发）。
  - **Android 进阶零拷贝与鸿蒙（OHOS）状态**：Android Phase 4 基础原生后端已落地，后续按需推进 `AHardwareBuffer` 外部纹理零拷贝与 `AImageDecoder`；鸿蒙 OHOS（`src/yacut/platform/ohos/` 与 `proj/OHOS/` 已有初期代码底座）当前置为 **Pending**，暂不纳入活跃排期与可用性承诺。
- **✅ 长期性能基准与内存回归体系**：
  - [`benchmarks/`](../benchmarks/README.md) 维护模块化 `yacut_benchmark` 套件（微基准 / GPU 1080p 色转·回读·65³ LUT / Lottie / Headless 播放 TTFF·Seek·掉帧卡顿遥测 / Scrub / 抽帧 / 导出 + VSS·RSS·PSS·GPU Alloc 内存水位）与自动化回归对比工具，各平台基线与历史快照见 [`benchmarks/reports/INDEX.md`](../benchmarks/reports/INDEX.md)。

---

## 3. 分阶段演进路线图

```mermaid
flowchart LR
    M1["Milestone 1\n底座夯实与性能收口\n(✅ 已收口)"] --> M2["Milestone 2\nPreset 体系与 yacut-cli MVP\n(✅ 已收口)"]
    M2 --> M3["Milestone 3\n独立 Effect 组件\n+ Shader 编译/遮罩/矢量\n(🟡 核心与 CLI 已落地)"]
    M3 --> M4["Milestone 4\n专业音频 · 文字字幕\n与 NLE 表现力补齐\n(🟡 核心已落地)"]
    M4 --> M5["Milestone 5\n移动端进阶与\n高阶 NLE 工程能力\n(🟡 iOS/Android 与恢复/续导已落地)"]
```

### Milestone 1：底座夯实、专业色彩与桌面/Linux 硬件管线（✅ 已收口）

目标：确保引擎面对真实手机、相机、无人机与专业后期素材时，在方向、色彩、编解码、性能与显存水位上完全可靠。

**已完成项**：
- [x] **视频旋转元数据（`rotation_cw` / Display Matrix / SAR）全链路自动纠偏**（详见 [display_orientation_design.md](display_orientation_design.md)）。
- [x] **10-bit HDR（PQ / HLG）+ BT.2390 HDR→SDR 色调映射 + `RGBA16F` 线性预乘工作空间 + 10-bit HDR 监视器直通预览与 `mdcv`/`clli` 导出闭环**。
- [x] **ACES 2.0（`WorkingColorSpace::aces_cg`）+ 桌面端 OpenColorIO v2 + `.cube` 3D LUT + 无头 ICC v2/v4 色彩管理**。
- [x] **桌面与嵌入式 Linux 硬件编解码 + 许可分流软编 + 带 Alpha 透明视频导出**（ProRes 4444/XQ · WebM VP9 Alpha · macOS HEVC Alpha `'muxa'`；详见 [video_encoding_plan.md](video_encoding_plan.md)）。
- [x] **矢量动效与动图生态 + WebP 编码 + 性能基准回归体系**（SVG & Lottie 均由内置 ThorVG v1.0.0 解码 + APNG/Animated WebP + [`benchmarks/`](../benchmarks/README.md)）。
- [x] **统一三段式草稿、泛型关键帧系统、基础构图与包围盒拾取**（`DraftDocument` L3/L2/L1 自动降级 + `update_params` JSON Patch、`core::AnimTrack<T>` + `ValueInterpolator<T>`、`rotation`/`anchor`/`opacity`/`crop` CPU·Metal·Vulkan 全通、音频 L1 `EffectParamsVersion` 64-sample Sub-block 音量关键帧与 ~5ms Gain Ramping、`clip.has_audio` + 默认轨道下标 `layer`、线程安全 `query_clip_bounds`/`hit_test`/`query_layer_bounds`；详见 [draft_implementation_plan.md](draft_implementation_plan.md)）。

**收口验收项（✅ 全部完成）**：
- [x] **Vulkan GPU Compute ODT 65³ 3D LUT 与 NV12/P010/BGRA8 回读下沉**：已落地 `readback.comp`（U8/NV12/P010 三档）Compute Pass（硬件 `sampler3D` + TPDF 抖动 + 紧凑打包回读），1080p ACES 2.0 ODT LUT 从 ~3.3 fps 提升至 **1,004.8 fps（0.995 ms）**，`RGBA16F→NV12` **2,462.4 fps（0.406 ms）**。
- [x] **Windows / Linux GPU 纹理零拷贝直通硬编**：已补齐 `VulkanGpuContext::export_platform_buffer()`（Windows 共享 D3D11 NT Handle / Linux DMA-BUF fd，复用 `readback.comp` 零 PCIe 写入）与 `FFmpegHwVideoEncoder::accepts_platform_buffer()`（`AV_PIX_FMT_D3D11` / `AV_PIX_FMT_VAAPI` 零拷贝直通，不支持时自动降级）。
- [x] **基于输出约束的反向分辨率推导**：`RenderPlan` 建图期按画布尺寸与片段全周期最大缩放 `EffectParams::max_abs_scale()` 静态分桶（`<=0.5×` 落半画布桶、`<=1.0×` 落 1× 画布桶、`>1.0×` 保持原尺寸桶，关键帧缩放零切桶跳变、零纹理池抖动），`ColorNormalizeOp` 执行严格等比降采样，画布几何与选框完全不变。
- [x] **素材级 IDT `.cube` 3D LUT、纯元数据色彩覆盖与 CPU LUT 兜底**：草稿 L3 `assets[id].idt`（`.cube` + `output_transfer` / `output_primaries`）、`assets[id].color_override`（`primaries`/`transfer`/`matrix`/`range`）与 `core::bake_idt_cube_lut()` 线性烘焙已全端打通 GPU 与 CPU `ColorNormalizeOp`（支持混剪 DJI `D-Log M` / Insta360 `I-Log` / GoPro `GP-Log` 与修正缺失/错误容器色彩标签；详见 [color_management.md](color_management.md)）。
- [x] **基础构图能力收尾**：四边归一化裁剪（Crop）、旋转/锚点/透明度与水平/垂直镜像翻转（`flip_x`/`flip_y`）已全端落地（片段级 `FillMode` 与 `scale` 不正交，按设计不进入引擎 `LayerTransform`）。

---

### Milestone 2：Workflow / Export Preset 体系与 `yacut-cli` MVP（✅ 已收口，面向 AI Agent 的无头闭环）

目标：在 Linux / macOS / Windows 无头环境下提供开箱即用的标准化 Preset 与结构化命令行工具，让 AI Agent 能够独立完成素材理解、粗剪编排、预检、视觉自检与平台合规交付。

- [x] **Workflow + Export Preset + Preflight 跨层一致性校验（详见 [workflow_and_export_presets.md](workflow_and_export_presets.md)）**：
  - 已落地 `src/yacut/editor/presets.{hpp,cpp}`：5 档 Editor Workflow Preset（`sdr_rec709` / `short_video_vertical` / `display_p3_wide` / `hdr_bt2020` / `aces_2_0_cinema`）与 17 档 Export Preset（YouTube/TikTok/B站 SDR·HDR、ProRes 母版/代理、透明动效、纯音频/ASR），以及 `ExportAudioOptions::target_lufs` 契约字段与 `libx265` 10-bit 软编放开；
  - 已落地 2 参数纯函数 `validate_preset_compatibility(EditorConfig, ExportConfig)`，在导出前拦截 SDR→HDR 伪直通与容器/Alpha/许可不兼容（`target_lufs` 现已由两遍响度归一化真实执行）。
- [x] **统一 CLI 协议与草稿强校验器（Draft Validator）**：
  - 统一 `--json` 结构化信封（`{"ok", "command", "data" | "error"}`、`export --json` JSON Lines 流式进度/结果事件、标准化退出码 `0/1/2/3`）；
  - 已落地版本化 JSON Schema 2020-12（[docs/schema/draft.v1.schema.json](schema/draft.v1.schema.json)）、人类与 AI Agent 编写指南（[docs/draft_v1_schema_guide.md](draft_v1_schema_guide.md)）及纯 C++20 字段级校验器 `src/yacut/draft/draft_validator.{hpp,cpp}`（JSON Pointer 路径定位、错误码、修复提示与可选素材/LUT 文件可达性检查）。
- [x] **核心子命令集（`yacut-cli` MVP，`apps/yacut_cli/`）**：
  - `yacut presets [--json]`：列出全部 5 档 Workflow 与 17 档 Export Preset。
  - `yacut probe <file>`：输出视频/音频/图片完整元数据（含 `rotation_cw`、展示宽高、有理帧率、色彩/HDR/DV 标签、多音轨/字幕流）。
  - `yacut inspect-video <file|draft.json>`：支持单帧/多点抽图、时间区间批量抽帧、Contact Sheet 网格拼图、`--detect-scenes` / `--contact-sheet auto --by-scene` 场景切分、`--show-bounds` / `--safe-area` / `--crop` / `--onion` 视觉与动效诊断及全关键帧扫描。
  - `yacut extract-audio <file|draft.json>`：快速导出 WAV（默认 16kHz 单声道供 ASR 识别）或 M4A。
  - `yacut validate <draft.json>`：串联 `validate_draft_json()` + `validate_preset_compatibility()`，离线校验草稿结构、素材可达性、时间线合法性与 Preset 兼容性，输出字段级 JSON Pointer 诊断。
  - `yacut export <draft.json> -o <out.mp4>`：离线渲染导出（支持 `--workflow`/`--preset` 与分辨率/FPS/码率/裁剪/透明/纯音频/字幕/`--cpu` 覆写及 JSONL 流式进度）。
- [x] **音频感知与草稿混音诊断子命令（MVP 延伸）**：
  - `yacut audio analyze <file|draft.json>`（底层 `media_audio_analyze.{hpp,cpp}`、`draft_audio_analyze.{hpp,cpp}`、`beat_detector.cpp`）：输出波形峰值/RMS 包络、ITU-R BS.1770-4 响度与 LRA、静音段、`--beats`（BPM/鼓点/Drop 检测）及 `--waveform <out.png>` 可视化混音诊断图；配合 `yacut audio at <draft.json>` 输出指定时刻分轨电平与 `clipping_risk`/`silent_gap` 快照。

---

### Milestone 3：独立 Effect 组件、动态 Shader 管线与特效生产 CLI（🟡 `.yafx` / 内置 Shader 编译器 / 遮罩与矢量生成器 ✅ 已落地）

目标：基于已落地的 `.yafx` 动态 Shader 与 Lua 5.4.7 沙箱底座，进一步补齐独立 **Effect 组件**、遮罩/程序化矢量渲染节点与 **AI 特效生产工具链**，实现“用户提供素材 → AI 创作/自检特效与转场 → 打包下发全端复用”（详见 [effect_package_design.md](effect_package_design.md) 与 [effects_and_ai_reference.md](effects_and_ai_reference.md)）。

**已完成项（✅）**：
- [x] **`.yafx` 动态特效/转场包底座、Lua 5.4.7 纯函数沙箱与 Phase 5 Multi-Pass GPU 编排（Phase 1–5 全链路）**：
  - 落地 `src/yacut/effect/`（`.yafx` ZIP/目录加载器、SHA-256 注册表及 `clone_snapshot()` 快照隔离、纯 C++ SPIR-V 能力白名单与配额门禁、`DirectUniformEvaluator` 与 `LuaEffectParamEvaluator` Lua 5.4.7 沙箱含指令熔断/2 MiB 内存限额/冻结白名单 stdlib）、`tools/pack_yafx.py` 跨平台 SPIR-V/MSL/metallib 打包工具、`hal::ICustomShaderRenderer`（Metal + Vulkan，共享 `hal/custom_shader_common.hpp` 与去重程序引用计数）与 `BoundedLruCache` / `EffectGpuCache`；
  - 打通声明式 `track.transitions[]`（`handle`/`ripple`/`overflow`）、单片段 `clip.effects[]` + `EffectOp`（与 `TransitionOp` 共用 `execute_yafx_package` 多 Pass 执行器）、`params.effects[id]` L1 关键帧与 `bypass` 热更、`YACutEditor::register_effect_package` 与单/多 Pass 执行（每 Shader 独立布局、`"rt_*"` 临时 RT 乒乓与早释放、`builtin:*` 条件短路），附 `burn_wipe.yafx` / `burn_wipe_lua.yafx` / `glow_burn_wipe.yafx` / `retro_prism.yafx` 及 Draft 17–20 跨 macOS Metal / Windows Vulkan 实测验收（含 UBSan 与整数/浮点溢出加固）。
- [x] **内置运行期 Shader 编译器与 AI 特效生产 CLI（`glslang` + `SPIRV-Cross` + `yacut effect check/pack`）**：
  - 静态内嵌裁剪版 `glslang` 与 `SPIRV-Cross`（`src/yacut/effect/shader_compiler.{hpp,cpp}`），全端零外部工具依赖；支持 Full GLSL 450 与 AI Body-Only 双模式、行号回映结构化诊断、SPIR-V 安全白名单校验、自动 `std140` UBO 反射与 MSL 2.3 转译、`EffectPackage::compile_inline(...)` 及 `.yafx` 明文裸目录/ZIP 直读；
  - 落地 `src/yacut/cli/cmd_effect.cpp`：`yacut effect check`（快速编译校验 + JSON 报错）与 `yacut effect pack`（零外部工具一键打包跨端 `.yafx`）。
- [x] **遮罩、引导轨、调节层、混合模式与 Lua 5.4/Skia 程序化矢量生成器**：
  - 全端落地 `MaskApplyOp`（`alpha`/`inv_alpha`/`luma`/`inv_luma` 跨轨蒙版）、`guide: true` 隐身蒙版轨、`adjustment: true` 调节层、6 种混合模式（`source_over`/`add`/`multiply`/`screen`/`overlay`/`soft_light` + L1 `blend_mode`），以及 `type: "graphic"` + Lua 5.4 4-module DSL（含 `anim.spring`）+ Skia 矢量后端与 `CanvasPass` 多输出端口管线。

**当前剩余项（⏳）**：
- [ ] **`effect preview` 一键出图封装**：按需提供基于标准测试图/素材的特效单命令预览封装。
- [ ] **视觉抠像与运动跟踪（VFX & CV 延伸）**：
  - 色度抠像（Chroma Key，含溢色抑制 Spill Suppression 与边缘羽化）与基于视觉模型的人像/主体智能抠图（Alpha Matting）；
  - 点跟踪与平面跟踪（Motion Tracking），支撑贴纸、字幕、马赛克或局部特效随画面主体绑定。

---

### Milestone 4：专业音频处理、语音智能与 NLE 表现力补齐（🟡 核心已落地）

目标：补全专业剪辑与口播/短视频生产中最关键的音频 DSP、语音智能、文字字幕与关键帧动画能力。

- [x] **变速不变调与 ITU-R BS.1770-4 响度归一化（主体已收口）**：
  - **变速不变调（Time-Stretch / Pitch Preservation）**：已落地零依赖纯 C++20 多声道流式 WSOLA `TimeStretcher`（0.25×–4.0×、周期 Hann COLA 窗 + 立体声/多声道相位一致互相关、实时预览与离线导出一致）与片段级 `clip.preserve_pitch`（默认 `true`）；
  - **响度归一化（ITU-R BS.1770-4 LUFS Normalize + 4× True Peak Limiter）**：已落地 `LoudnessMeter`（K-加权、400ms/100ms 门控综合/瞬时/短期响度、4× 多相 FIR 过采样真峰值）、`TruePeakLimiter`（可选接入 `AudioMixer`）与 `YACutExporter` 两遍响度归一化（WAV 与复用封装导出全面支持 `-14 LUFS` / `-16 LUFS` / `-23 LUFS` 与 `-1.0 dBTP` 上限）。
- [x] **文字与字幕轨（Phase 1A / 1B 已合入 `master`，详见 [subtitle_and_font_design.md](subtitle_and_font_design.md)）**：
  - 已落地 FreeType 2 + HarfBuzz + SheenBidi + libunibreak + ThorVG COLRv1 商用合规排版光栅化栈，支持 SRT / WebVTT / 基础 ASS / ASR 词级 JSON 解析序列化、声明式轨道文字与字幕轨两段式渲染（`TextRenderOp` `native_size` + Multi-Outlet 局部 `[start, end)` 与整段 `.yafx` 叠加 + 片段级关键帧动画 + Post-ODT 显示光叠加）、随包 SIL OFL 默认中英字体与系统回落、字体版权静态校验及 `burn_in` / `soft_mux` / `none` + 旁挂导出；Phase 2（**外挂 `subtitle` 轨按 Cue / 词区间或关键词规则挂载局部 `spans[]` 样式与局部 `[start, end)` `.yafx` 特效覆盖**、GPU Glyph Atlas、可选 `libass` 旁路、高级文字模板包）按需演进。
- [x] **通用关键帧与贝塞尔缓动动画系统（Keyframes & Easing）**：核心泛型 `core::AnimTrack<T>`（`double`/`int64`/`BigNumber`/`bool`/`Vec2·3·4`/`ColorRGBA`/`string`，比例缓动 + Value Graph 相对手柄 + `Vec2·3` 空间路径）与视频/文字（位移/缩放/旋转/锚点/透明度/裁剪）、音频（`volume` Sub-block 爬坡）及特效/转场动态 `params.effects[id].args` 已全通；后续随 Milestone 3/4 扩展曲线变速（`speed_curve` L2 积分 LUT）与 360° Reframe 四元数 SLERP。
- [x] **音乐节拍/Drop 检测与草稿级混音诊断 CLI**：已落地 `yacut audio analyze --beats`（Spectral Flux Onset + BPM / Beat Grid / Drop）、`yacut audio analyze <draft.json> --waveform <out.png>`（叠合波形/短时 LUFS/切点/异常静音检测）与 `yacut audio at <draft.json>`（分轨电平/`clipping_risk`/`silent_gap` 快照）。
- [ ] **其余专业音频 DSP 与独立音频处理 CLI（`yacut audio ...`）**：
  - **背景音乐自动闪避（Audio Ducking）**与混音热路径 SIMD / `vDSP` 向量化加速（保持预览与离线导出确定性一致）；
  - 独立音频处理 CLI（裁剪、拼接、混音、变速不变调、响度标准化、降噪/人声分离插件钩子）。
- [ ] **语音识别与语音合成（STT / ASR & TTS）**：
  - 集成语音转文字（STT，含词级时间戳，支撑自动字幕生成与按文稿/语义粗剪）与文本转语音（TTS，支撑配音与旁白生成）。

---

### Milestone 5：移动端进阶与高阶 NLE 工程能力（🟡 iOS / Android、生命周期恢复 Phase 1–4 与断点续导已落地）

目标：完善移动端零拷贝与轻量色彩闭环，补齐面向重度交互式宿主与大规模工程的高阶 NLE 能力（含 P1 优先级增量编辑与 Undo/Redo），持续沉淀创意资产飞轮。

- [x] **iOS 15+ 原生平台、模块化 ObjC/Swift SDK 与 Preview App（详见 [proj/iOS/README.md](../proj/iOS/README.md)）**：
  - 复用 `platform/apple/` Metal / VideoToolbox / AudioToolbox / ImageIO，落地 `src/yacut/platform/ios/`（`IosVideoSurface` `CAMetalLayer` 上屏 + `IosAudioOutput`）；
  - 落地 `proj/iOS/YACut.xcworkspace`、模块化 `YACut.framework`（支持 Swift `import YACut` 与 `build_xcframework.sh` 双切片打包）与纯 Swift `YACutPreview` App，完整桥接编辑/播控/导出/抽帧、生命周期恢复、退后台 `beginBackgroundTask` 断点续导与 `render.*`/`audio.*` + `YACutPerfMetric` 性能遥测。
- [x] **Android 8.0+ 原生平台、Kotlin/JNI SDK 与 Compose Preview App（Phase 4 已完成，详见 [proj/Android/README.md](../proj/Android/README.md)）**：
  - 落地 `src/yacut/platform/android/`：`AndroidVideoSurface`（`VK_KHR_android_surface` Vulkan 零回读上屏 + `ANativeWindow_lock` CPU 自动回退）、`AAudioOutput`（API 26+ 低延迟音频与断连自愈）、`MediaCodecVideoDecoder` / `MediaCodecVideoEncoder`（H.264/HEVC/VP9/AV1 硬解与 H.264/HEVC 硬编，不支持或回收失效时自动回落纯 LGPL FFmpeg 软解/软编）；
  - 落地 `proj/Android/` 多模块 Gradle 工程（`:yacut-sdk` Kotlin/JNI AAR + `:app` Jetpack Compose Preview App，`minSdk=26`、`compileSdk=35`、`arm64-v8a` 16KB 页对齐，CMake `3.31.6` / NDK `28.2.13676358`）、`scripts/android/build-ffmpeg-android.sh`（纯 LGPL FFmpeg 7.1.1）、`scripts/android/build-android-preview.sh` 与 `android-arm64` CMake 预设，完整对接 L1–L4 生命周期恢复、Surface 同步解绑、后台断点续导与 `render.*`/`audio.*` + `YACutPerfMetric` 性能监控。
- [x] **跨平台生命周期与硬件资源恢复（Phase 1–4）及分段断点无损续导（详见 [lifecycle_and_recovery_design.md](lifecycle_and_recovery_design.md)）**：
  - 已完成 L1–L4 四级恢复闭环（iOS / Android / macOS / Windows / Linux 编解码、音频、Swapchain/Surface 与 GPU Device Lost 恢复，及 `YACutEditor::{suspend, resume_player, replace_surface, trim_memory}`）；
  - 已完成分段断点无损续导（`YACutExporter::{pause_and_checkpoint, start_from_checkpoint, discard_checkpoint}`、`ExportCheckpoint` JSON 序列化、规范化整份 `DraftDocument` 与外部资产元数据 SHA-256 指纹校验、无损 PCM 中间件单次 AAC 拼接及 2-Pass LUFS 缓存）。
- [ ] **增量编辑、移动端进阶与长期工程能力**：`增量编辑与 Undo/Redo 历史栈` 已提优至 **P1-10**；其余长期演进项（Android 零拷贝/移动端轻量色管、物理 Linux 硬件回归、Compound Clip / Proxy Media、资产飞轮及远期低优 360° 全景支持）已统一收口至下方 [第 5 节：长期目标项（Long-Term Pillars）](#5-长期目标项long-term-pillars)。

---

## 4. 近期核心缺口与优先级映射

> 下表聚焦截至 2026-12-31 的近期可执行缺口（按 **Beta 发布最高优 → P0 → P1** 排序）；持续演进的长期主线见 [第 5 节](#5-长期目标项long-term-pillars)，详细排期见 [next_priorities.md](next_priorities.md)。

| 缺口类别 | 具体能力 | 归属阶段 / 支柱 |
| --- | --- | --- |
| **🔥 Beta 版本发布（#1 最高优）** | **`YACut-cli` 跨平台预编译 Beta 发行包（GitHub Releases / Homebrew / Scoop）**、外部开箱可用性闭环、审核复现套件与端到端评测（三仓 Skill、CLI `--help` 对齐 `41f8010`、`check-skills.mjs` 0 错 0 警与 `194.9 → 138.63 KiB` 瘦身及 Review Deck 审片闭环已落地） | [next_priorities.md](next_priorities.md) P0-1 |
| 解码并发重构 | `DecodeSession` 审计缺陷修复与分层状态机重构 + `player.cpp` `suspend(light)->resume->play` 死锁修复 | P0-3 / 支柱 ② |
| 协同审片进阶 | Review Deck 画布点击 `hit_test` 对象拾取、带笔迹快照回传（`annotated_image_path`）、桌面 `--watch`、A/B 对比、安全区叠层与画布工具（比例/背景/封面）实装（多轨缩略图/音频波形时间轴、`get_clip_bounds` 悬停 OBB 选框、轨道 `guide`/`matte` 徽标、120fps 离线导出与 15 语种 i18n 已落地） | P1-3 / 支柱 ⑨ |
| 高阶色彩与抠像 | Log/Oklab 色阶与曲线、Auto Exposure/WB、Shot Match、CLAHE 与 Chroma Key + Despill | P1-5 / 支柱 ③ |
| 外部算法插件 | 商用干净的外部算法插件边界（Alpha Matting、运动跟踪/防抖、OCR、降噪、STT/TTS） | P1-6 / 支柱 ⑤ |
| CLI 实测摩擦消解 | `yacut export --lufs <target\|none>` 覆盖、随包外部 `.yafx` 扩充、`UNKNOWN_EFFECT_ASSET` 强校验与 `effect preview` 封装 | P1-8 / 支柱 ④⑥ |
| Agent 上下文瘦身 | **素材接触表与审片多模态上下文治理**：优化 `inspect-video --contact-sheet` 默认单格分辨率 / JPEG 体积与 VLM Token 预算、精简文本/JSON 场景摘要与单次看图时间码笔记复用、重型素材分诊子 Agent 隔离 | P1-9 / 支柱 ⑩ |
| 增量编辑与 Undo/Redo | 结构化草稿增量编辑命令 API 与可回溯 Undo/Redo 历史栈（已提优至 P1） | P1-10 / 支柱 ⑦ |
| 文本与字幕（Phase 2） | **外挂 `subtitle` 轨局部字词样式（`spans[]`）与局部 `[start, end)` `.yafx` 特效覆盖**、GPU Glyph Atlas、可选 `libass` 旁路（Phase 1A/1B 核心排版/烧录/软封包已落地） | Milestone 4 / 支柱 ①⑥ |

---

## 5. 长期目标项（Long-Term Pillars）

围绕 **Beta 发布** 这一当前最紧迫目标之后，引擎与工具链的长期演进统一收口为以下 **10 大支柱**（鸿蒙 OHOS 保持 **Pending** 不纳入活跃支柱；360° 全景 / 球面元数据 `sv3d`/`st3d` 归为远期低优项）：

1. **音视频正确性**
   - 帧精确剪辑、变速（含曲线变速 `speed_curve`）、倒放、音画硬件主时钟同步；
   - 复杂真实素材鲁棒性（手机录屏剧烈 VFR/CFR、坏帧自愈、超长 Edit List、旋转/SAR/HDR 元数据）；
   - 容器、字幕（含外挂 `subtitle` 轨 Phase 2 局部样式/特效）与透明 Alpha 通道封装全链路一致性。
2. **性能和稳定性**
   - `DecodeSession` 分层状态机重构与 `player.cpp:361` 死锁根治（P0-3），消灭并发 UAF / Data Race / 同池死锁；
   - 全链路零拷贝解码/渲染/硬编，长视频与高并发审片场景内存/显存/句柄零泄漏；
   - 4K/60–120fps 播放、Scrub 与离线导出吞吐持续基准回归。
3. **高阶色彩科学**
   - ACES 2.0 / OpenColorIO v2 全链路精调与节点级 `ACEScg ↔ ACEScct` 实时调色原语；
   - Log/Oklab 空间色阶与色调曲线、Auto Exposure / Auto WB、跨镜头 Shot Match、CLAHE 去雾与防闪烁策略；
   - 绿/蓝幕 Chroma Key（含 Despill 与边缘羽化）及 HDR10 / HLG / Display P3 交付精调。
4. **高阶声音科学**
   - ITU-R BS.1770-4 LUFS 响度与 4× 真峰值限制、`yacut export --lufs <target|none>` 显式覆盖；
   - 背景音乐 Audio Ducking（含 `< 0.8 s` 短气口迟滞防抽吸）、混音热路径 SIMD / `vDSP` 向量化；
   - 人声降噪/动态处理插件钩子、独立音频处理 CLI 及 WAV `> 4 GB` RF64 封装支持。
5. **智能算法和生成式智能**
   - 严守商用许可红线的外部算法插件体系：主体/人像抠图（Alpha Matting）、点/平面运动跟踪与防抖、画面 OCR、词级时间戳 STT 与 TTS 配音；
   - Style Extraction Meta-Skill（从多轮审片定稿反向萃取个人剪辑风格模板）与生成式剪辑能力演进。
6. **特效资产**
   - 随预编译发行包扩展高质量外部 `.yafx` 滤镜/转场/LUT 资产库并收紧 `UNKNOWN_EFFECT_ASSET` 校验；
   - 持续丰富 Lua 5.4 / Skia 矢量图表与动效包、明文 GLSL 模板、`effect preview` 封装与 `YACut-craft` 垂直行业模板生态。
7. **架构设计防劣**
   - 严格守护 L3 / L2 / L1 热更新边界、锁顺序与线程归属规范、HAL / Core / Editor 物理分层；
   - 落地结构化增量编辑命令 API 与 Undo/Redo 历史栈（P1-10）、Compound Clip 草稿入口与跨帧 `RenderPlan` 缓存、4K/长 GOP 代理媒体（Proxy Media）；
   - 远期低优保留 360° 全景 Equirectangular Reframe 与 `sv3d`/`st3d` 透传扩展位。
8. **测试覆盖**
   - 扩充核心单测与端到端黄金帧（SSIM/PSNR）+ 音频指标自动化回归；
   - 完成 macOS / Windows / Linux（含物理 Linux GPU / VA-API / NVDEC / V4L2 / ALSA）硬件编解码与 GPU 实机回归；
   - 持续覆盖 Sanitizers（ASan/UBSan/TSan）、Fuzz 语料与多会话并发/长稳压测。
9. **审片台和移动端**
   - **Review Deck 审片台**：补齐画布点击 `hit_test` 拾取、带笔迹当帧 PNG 快照（`annotated_image_path`）、`--watch` 热重载、A/B 对比、平台安全区叠层与画布工具（比例/背景/封面）实装（P1-3）；
   - **移动端（iOS / Android）**：落地 Android `AHardwareBuffer` 外部纹理零拷贝、NDK `AImageDecoder`，以及移动端硬件 sRGB 线性工作纹理与无 OCIO 精简 `BuiltinColorBackend` Log/ODT。
10. **Agent 上下文演进和防劣**
    - **Skill 体积预算与自动化质检**：以 `scripts/check-skills.mjs` 守住 0 死链、0 孤儿文档、DRY 去重、跨宿主 frontmatter 安全与 `YACut-craft` 同步一致；
    - **契约零漂移与领域共识词锚定**：持续保证 CLI `--help` / Draft v1 Schema / 特效契约与 `yacut-editor` Skill 零漂移，强化高密度领域共识词（NLE/Skia/LUFS/色彩科学）精准锚定；
    - **多模态审片与接触表上下文瘦身（P1-9）**：优化接触表 VLM 瓦片分辨率/压缩预算、单次读图转文字时间码笔记复用、迭代仅复检受影响帧与重型素材分诊 Subagent 隔离；
    - **端到端 Agent 评测基线与防退化回归**：建设真实剪辑任务的首轮 `validate` 通过率、成片画质/音质与 Token 成本回归评测。
