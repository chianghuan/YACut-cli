# YACut 导出链路与形态切换设计

> **状态**：已实现（以 `YACutEditor` / `YACutExporter` C++ API 及 iOS `YACut.framework` / Android `:yacut-sdk` AAR 提供）。已完整落地跨平台硬件与许可分流软件视频编码（Apple VideoToolbox、Android `AMediaCodec`、Windows NVENC/QSV/AMF/MF、Linux NVENC/VA-API/V4L2 M2M、`SVT-AV1`/`OpenH264`/`libvpx-vp9`/`prores_ks`）、桌面及 Apple 端 GPU 零拷贝硬编导出（Apple Metal → IOSurface `CVPixelBuffer` → VideoToolbox、Windows Vulkan → `D3D11VA` NT Handle → `FFmpegHwVideoEncoder`、Linux Vulkan → `VA-API` DMA-BUF → `FFmpegHwVideoEncoder`；Android 当前走 Vulkan `readback.comp` `NV12` → `MediaCodecVideoEncoder`，`AHardwareBuffer` 零拷贝硬编规划中）、Vulkan GPU 3D LUT ODT 回读（`readback.comp`）与 `NV12`/`P010`/`BGRA8` 回读导出、10-bit HDR（PQ/HLG + `mdcv`/`clli`）、透明 Alpha 视频导出（ProRes 4444/XQ · WebM/MKV VP9 Alpha · macOS HEVC Alpha）、两遍 LUFS 响度归一化（ITU-R BS.1770-4 + 4× 真峰值砖墙限幅）、多音频编码与纯音频 WAV 44B/68B 直写、有理帧率时间基、`.part` 原子落盘以及 **Segment-Checkpoint 后台暂停与断点续导**（`ExportCheckpoint` / `pause_and_checkpoint()` / `start_from_checkpoint()` / `discard_checkpoint()`）；未实现边界见第 8 节。详细接口以 [exporter.hpp](../src/yacut/editor/exporter.hpp)、[export_checkpoint.hpp](../src/yacut/editor/export_checkpoint.hpp)、[export_remux.hpp](../src/yacut/editor/export_remux.hpp)、[editor.hpp](../src/yacut/editor/editor.hpp) 与 [video_encoder.hpp](../src/yacut/hal/video_encoder.hpp) 为准，生命周期恢复全景见 [lifecycle_and_recovery_design.md](lifecycle_and_recovery_design.md)，封面导出与平台交付规范见 [cover_export_design.md](cover_export_design.md)，格式与许可全景见 [media_format_support_matrix.md](media_format_support_matrix.md) 与 [video_encoding_plan.md](video_encoding_plan.md)。
> **关联模块**：`yacut::editor`、`yacut::pipeline`、`yacut::core`、`yacut::hal`、`yacut::ffmpeg`、`yacut::platform::apple`、`yacut::platform::android`

## 1. 设计目标与场景约束

导出链路在一套统一抽象下同时覆盖三类宿主形态：

1. **移动端（iOS / Android，资源受限）**：硬件编解码会话数量与内存预算严格受限，编辑预览与导出互斥存在；要求从预览切入导出、以及导出完成/取消切回预览时**复用已热的容器读取器、硬件解码会话与离屏渲染器**，避免销毁再重建硬解带来的数百毫秒卡顿与瞬时会话超限。
2. **桌面端（Windows / macOS / Linux，编辑与后台导出并行）**：支持在保持当前预览播放与继续编辑的同时，在后台独立执行导出任务，两者状态隔离、互不争抢游标。
3. **无界面 CLI / AI Agent（Headless）**：无需创建窗口、`VideoSurface` 或音频输出设备，加载草稿后直接进入导出形态并输出目标容器文件。

---

## 2. 核心抽象：`YACutEditor` 的克隆与形态切换

`YACutEditor` 作为唯一领域主体，通过 **轻量克隆（`clone`）** 与 **原位形态切换（`retarget`）** 两个正交原语覆盖全部场景（实现见 [editor.cpp](../src/yacut/editor/editor.cpp)）：

```mermaid
stateDiagram-v2
    [*] --> Idle: create() + load(draft)
    Idle --> Player: attach_surface(surface, audio, cfg)
    Idle --> Exporter: attach_exporter(cfg)
    Idle --> Grabber: attach_grabber(cfg)

    Player --> Exporter: retarget_to_exporter(cfg)\n[保留热 Reader/Decoder/Renderer，解绑外部 Surface/Audio，激活 Exporter]
    Exporter --> Player: retarget_to_player(surface, audio, cfg)\n[释放 Encoder/Muxer，保留热 Reader/Decoder/Renderer，恢复 PreviewBookmark]
    Player --> Grabber: retarget_to_grabber(cfg)
    Grabber --> Player: retarget_to_player(surface, audio, cfg)

    Player --> Idle: detach_target() [保留热管线与渲染器]\nrelease_resources() [彻底释放全部重资源]
    Exporter --> Idle: detach_target() [释放 Encoder/Muxer，保留热管线]\nrelease_resources() [彻底释放全部重资源]
```

### 2.1 场景映射

| 场景 | 调用路径 | 资源行为 |
| --- | --- | --- |
| **桌面端并行导出** | `auto bg = editor.clone();`<br>`bg->attach_exporter(cfg);` | `clone()` 仅复制轻量拓扑（`EditorContent`、`EffectParams` 快照、`BackendRegistry`、`color_backend` 与 `metrics`），**零重资源**；`bg` 独立建立自己的解码、渲染与编码链，导完析构整套释放，原 `editor` 预览零干扰 |
| **移动端互斥导出** | `editor.retarget_to_exporter(cfg);`<br>导完/取消 → `editor.retarget_to_player(surface, audio, pcfg);` | **原位复用**共享 `EditorPipeline`（各轨已打开的 `MediaStreamReader`、`IVideoDecoder` 硬解会话 / `SoftAudioDecoder`）与离屏 `IRenderer`；切离预览时解绑外部 `VideoSurface`/`IAudioOutput` 并记录 `preview_bookmark_playhead_`，离开导出时立即销毁 `Encoder`/`Muxer` |
| **CLI 离线导出** | `create()` → `load(json)` → `attach_exporter(cfg)` → `exporter().start()` → `wait()` | 全程无窗口、无音频设备，单份离线管线跑完即毁 |

### 2.2 控制面门面（`player()` / `exporter()` / `grabber()`）跨 `retarget` 生命周期契约

`YACutPlayer`、`YACutExporter` 与 `YACutGrabber` 均为 `YACutEditor` 内置的**终身稳定薄门面**（与 `YACutEditor` 同生命周期，地址永不改变），`retarget` 仅切换其内部激活绑定：

- **对已持有的 `player` 引用**：
  - 处于 `EditorTarget::player`（激活态）：`play() / pause() / seek() / stop() / scrub_*()` 正常驱动共享管线与当前 `VideoSurface`；
  - `retarget_to_exporter(...)` 切走期间（非激活态）：原 `player` 引用**仍然合法、零 UAF**；`player.snapshot()` 安全返回切走前冻结的快照，主动播控调用返回 `ErrorCode::not_ready`；
  - 再次 `retarget_to_player(...)` 切回后：同一个 `player` 引用原地重新激活，并自动按 `preview_bookmark_playhead_` 显式 `seek` 复位共享源游标与首帧。
- **对已持有的 `exporter` 引用**：
  - 处于 `EditorTarget::exporter`（激活态）：装入本次 `ExportConfig`，`start() / pause_and_checkpoint() / start_from_checkpoint() / cancel() / wait() / snapshot() / active() / running()` 全部可用；
  - `retarget_to_player(...)` 切走后（非激活态）：`deactivate()` 卸下导出 Sink 并确保工作线程收束，所有 `IVideoEncoder` / `IAudioEncoder` / `IMuxer` 均已在导出线程结束或暂停封口时彻底销毁释放；原 `exporter` 引用仍合法，`exporter.snapshot()` 安全保留最近一次导出的终态或暂停态快照（`completed / cancelled / failed / paused`、总帧数、后端名与错误码）；此时调用 `exporter.start()` 返回 `ErrorCode::not_ready`；
  - 下次再次 `retarget_to_exporter(new_config)` 时：同一门面装入新配置，状态重置为 `ExportState::idle`，先前通过 `set_progress_callback()` 注册的回调继续保持有效。
- **防呆保护**：当 `exporter` 处于 `ExportState::running` 时，调用 `retarget_to_player(...)`、`retarget_to_grabber(...)`、`retarget_to_exporter(...)`、`detach_target()` 或 `load()` 均直接返回 `ErrorCode::invalid_argument`，避免误调用掐断正在进行的导出；调用方须先 `wait()`、`pause_and_checkpoint()` 或显式 `cancel()`。

---

## 3. 资源生命周期与复用边界

### 3.1 为什么 `retarget` 保留 `Reader` / `Decoder` / `IRenderer`，而释放 `Encoder` / `Muxer`？

- **解码与渲染侧重资源跨形态同构**：
  - `EditorPipeline`（[editor_pipeline.hpp](../src/yacut/editor/editor_pipeline.hpp)）封装 `VideoPipeline` + `AudioPipeline` + `EpochBarrier`，连同离屏 `IRenderer`（Vulkan / Metal / CPU，含 GPU Context、Shader 管线、3D LUT 与固定 `canvas` 纹理池）一起直接归 `YACutEditor` 持有，与 `VideoSurface`、`YACutPlayer`、`YACutExporter` 完全解耦。
  - 切换形态时经 `EpochBarrier::run(run_epoch, export_in)` 递增 `epoch` 复位复用解码器与 `MediaStreamReader` 到 `export_in`，不重建硬件解码会话，也不重配离屏 `canvas` FBO 尺寸。
  - 若先前以无音频方式构建管线（例如从纯视觉 `Grabber` 切入含音轨导出），`ensure_shared_pipeline(need_audio)` 会按需重建共享管线并补齐 `AudioPipeline`。
- **编码与封装资源仅在单次导出运行期存活**：
  - `IVideoEncoder`、`IAudioEncoder` 与 `ffmpeg::Muxer`（或 WAV `std::ofstream`）全部在导出工作线程 `run_export()` 内创建，并在 `write_trailer` / `close` 后立即销毁，第一时间归还硬件编码会话与文件句柄。

### 3.2 `retarget` 资源留存矩阵

| 资源项 | `Preview → Export` | `Export → Preview` | `release_resources()` / 析构 |
| --- | --- | --- | --- |
| 线程池（`EditorRuntime`）、`BackendRegistry`、`IColorManagementBackend` | **保留复用** | **保留复用** | 析构释放（共享时按引用计数） |
| `EditorPipeline` 视频侧（`ClipSessionManager`、`MediaStreamReader`、硬/软解码会话） | **保留复用**（`EpochBarrier` 复位至 `export_in`） | **保留复用**（`seek` 恢复 `preview_bookmark_playhead_`） | **彻底销毁** |
| `EditorPipeline` 音频侧（`AudioTrackDecoder` + `AudioMixer`） | **保留复用**（若旧管线无音频则按需补建） | **保留复用** | **彻底销毁** |
| 离屏渲染器 `IRenderer`（Vulkan / Metal / CPU：GPU Context、Shader、3D LUT、固定 `canvas` 纹理池） | **保留复用** | **保留复用** | **彻底销毁**（先拆管线还纹理，再 `reset_pools()`） |
| 外部 `std::shared_ptr<VideoSurface>` / `IAudioOutput` | **立即解绑**（记录 `preview_bookmark_playhead_`） | **重新绑定**宿主传入的新有效实例 | 未绑定 / 解绑 |
| `PreviewSink` / `PlaybackClock` / `SpscAudioRingBuffer` | **销毁** | **按需创建** | **彻底销毁** |
| `ExportSink` / `VideoCommitter` / `AudioCommitter` / `IVideoEncoder` / `IAudioEncoder` / `IMuxer` | **导出 `start()` 时创建，结束即毁** | **已销毁** | **彻底销毁** |

> [!IMPORTANT]
> **外部 `VideoSurface` 不跨形态私自缓存**：移动端（尤其 Android 跳转导出页或退后台）预览 `Surface` 可能随时被系统销毁。`detach_target()` / `retarget_to_exporter()` 立即解绑外部 `VideoSurface`，仅保留 `preview_bookmark_playhead_`；切回预览时由宿主显式传入当前有效的 `std::shared_ptr<VideoSurface>` 与 `IAudioOutput`。若停机排空遇到极端超时，在途协程会转交后台回收保活，主侧隔离句柄避免悬垂。

---

## 4. 共享前端、GPU 输出路径与编码封装拓扑

预览与导出共享完全相同的前端媒体图与离屏渲染器（保证所见即所得），导出末端按平台与输出需求自动选择零拷贝直通、GPU YUV/BGRA 回读或纯音频 WAV 直写路径：

```mermaid
flowchart LR
    subgraph Driver["驱动源（按形态切换）"]
        PDriver["Preview 驱动\nTokenPump(playback)\nPlaybackClock + 允许迟到早停"]
        EDriver["Export 驱动\nTokenAdmission(4 槽)\nOutputKind::export_ · 无时钟 · 零丢帧"]
    end

    subgraph SharedVideo["共享视频与渲染前端（YACutEditor 常驻复用）"]
        VPlan["RenderPlan + execute_render_plan"] --> VDec["ClipSessionManager\n(硬解优先 + 软解兜底)"]
        VDec --> VComp["RenderNodeEvaluator + IRenderer\n(Vulkan / Metal / CPU · 固定 canvas 尺寸)"]
    end

    subgraph VideoTail["视频导出末端（VideoCommitter）"]
        ESink["ExportSink\n(按 TokenId 严格保序 + CFR 空隙帧)"]
        ESink -->|"同尺寸且无 Alpha + 硬编支持"| ZeroCopy["GPU 零拷贝直通 (export_platform_buffer)\nApple IOSurface / Win D3D11VA NT Handle / Linux VA-API DMA-BUF\n(含 output_color_lut ODT)"]
        ESink -->|"软编 / Alpha / 异尺寸或回落"| Readback["GPU Readback (含 Metal / Vulkan readback.comp 3D LUT)\n(NV12 / P010 或 BGRA8 + Resample)"]
        ZeroCopy --> VEnc["IVideoEncoder\n(VideoToolbox / MediaCodec / FFmpegHw / FFmpegSoft)"]
        Readback --> VEnc
    end

    subgraph SharedAudio["共享音频前端（YACutEditor 常驻复用）"]
        ATrack["AudioTrackDecoder × M"] --> AMix["AudioMixer\n(多轨混音 + Soft Limiter)"]
    end

    subgraph AudioTail["音频导出末端"]
        AOff["OfflineAudioSink\n(1024 样本/块 · SampleConverter)"] --> AEnc["IAudioEncoder\n(AT / MF / FFmpeg)"]
        AOff -.->|"纯音频 WAV 直写"| WavWriter["export_wav.cpp\n(44B RIFF / 68B EXTENSIBLE)"]
    end

    Mux["ffmpeg::Muxer (std::mutex 串行交错)\n→ 同目录 .mf_<seq>.part → 原子重命名"]

    PDriver -.-> VComp
    EDriver -.-> VComp
    VComp -->|Export| ESink
    AMix -->|Export| AOff
    VEnc --> Mux
    AEnc --> Mux
```

---

## 5. 视频与音频编码后端、硬件加速与许可分流

### 5.1 全平台视频编码后端选择与回落顺序

导出建图时（[`exporter.cpp`](../src/yacut/editor/exporter.cpp) `create_configured_video_encoder`；帧提交器 `VideoCommitter` / `AudioCommitter` 位于 [`export_committers.hpp`](../src/yacut/editor/export_committers.hpp)）按以下顺序协商编码器：

1. 若 `ExportVideoOptions::preferred_backend` 非空，仅尝试 `BackendRegistry` 中该名称的 `BackendKind::encoder`；
2. 否则按注册顺序依次探测 `BackendRegistry` 中所有可用的硬件/平台编码后端并调用 `configure()`，首个配置成功者生效；
3. 若所有硬编后端均不可用或不支持目标规格（如 10-bit、AV1、VP9、Alpha 或超大分辨率），且 `allow_software_fallback == true`，自动回落 `ffmpeg::FFmpegSoftVideoEncoder`；若为 `false` 则直接返回最后一个硬编错误码（默认 `unsupported_format`）。

| 平台 | 硬件 / 平台编码实现 | 探测顺序与支持规格 | 软编兜底（[`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp)） |
| --- | --- | --- | --- |
| **macOS / iOS** | `VideoToolboxVideoEncoder`<br>([`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp)) | **H.264**（8-bit，低延迟 IPPP 防 B-pyramid 错帧）；<br>**HEVC**（8/10-bit Main10，及 macOS **HEVC with Alpha** `'muxa'` `32BGRA`）；<br>**AV1**（M3+ 强制硬件探测，无硬件返回 `unsupported_format`）；<br>**ProRes**（`apco`/`apcs`/`apcn`/`apch` 10-bit `P210`，及 `ap4h`/`ap4x` 4444/XQ `32BGRA` 带 Alpha）；<br>不支持 VP9（直接回落软编） | H.264 / HEVC / AV1 / VP9 / ProRes（见 5.2 节许可分流） |
| **Android（API 26+，已落地）** | `MediaCodecVideoEncoder`<br>([`mediacodec_video_encoder.cpp`](../src/yacut/platform/android/mediacodec_video_encoder.cpp)) | **H.264**（`video/avc`，8-bit，最高 4096×4096）；<br>**HEVC**（`video/hevc`，8-bit，最高 4096×4096）；<br>输入依次协商 `COLOR_FormatYUV420SemiPlanar`（NV12）→ `Planar`（I420）→ `Flexible`；`configure()` 内探测单帧预提取 SPS/PPS/VPS 后重建干净编码会话；不支持 10-bit / Alpha / AV1 / VP9 / ProRes（自动回落软编）；运行期遭系统回收返回 `ErrorCode::session_invalidated` | 纯 LGPL 软编（Android 构建强制 `YACUT_ALLOW_GPL_CODECS=OFF`，见 5.2 节） |
| **Windows** | `FFmpegHwVideoEncoder`<br>([`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)) | **H.264**：`h264_nvenc` → `h264_qsv` → `h264_amf` → `h264_mf`；<br>**HEVC (8/10-bit)**：`hevc_nvenc` → `hevc_qsv` → `hevc_amf` → `hevc_mf`；<br>**AV1 (8/10-bit)**：`av1_nvenc` → `av1_qsv` → `av1_amf` → `av1_mf`；<br>**VP9**：`vp9_qsv`；<br>ProRes 与所有带 Alpha 导出自动跳过硬编走软编 | 同上 |
| **Linux（桌面 + 嵌入式）** | `FFmpegHwVideoEncoder`<br>([`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)) | **H.264**：`h264_nvenc` → `h264_vaapi` → `h264_v4l2m2m`；<br>**HEVC (8/10-bit)**：`hevc_nvenc` → `hevc_vaapi` → `hevc_v4l2m2m`；<br>**AV1 (8/10-bit)**：`av1_nvenc` → `av1_vaapi`；<br>**VP9**：`vp9_vaapi` → `vp9_qsv`；<br>其中 `*_vaapi` 内部建立 `AV_HWDEVICE_TYPE_VAAPI` 与 `AVHWFramesContext` 将 CPU `NV12`/`P010` 帧上传至 VA-API 表面；`*_v4l2m2m` 禁用 B 帧且优先级高于软编 | 同上 |

### 5.2 软编许可分流（`YACUT_ALLOW_GPL_CODECS`）

为兼顾开源构建与商业闭源发行的许可证与专利合规边界，[`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp) 在编译期与运行期通过 `YACUT_ALLOW_GPL_CODECS`（及 `SoftVideoEncoderOptions::allow_gpl_codecs`）严格分流：

| 视频编码 | 开源模式（`YACUT_ALLOW_GPL_CODECS=ON`） | 商业闭源模式（`YACUT_ALLOW_GPL_CODECS=OFF`） | 像素格式与特性 |
| --- | --- | --- | --- |
| **H.264** | 优先 `libx264`（GPL）→ 回退 `libopenh264`（BSD-2） | 屏蔽 `libx264`，**仅探测 `libopenh264`（BSD-2，无 B 帧）** | `YUV420P`（8-bit） |
| **HEVC** | `libx265`（GPL，8-bit） | **显式返回 `unsupported_format`**，严禁回落 GPL `libx265` | `YUV420P`（8-bit；10-bit HEVC 须走硬编） |
| **AV1** | `libsvtav1`（SVT-AV1，BSD-3 + 免专利）→ `libaom-av1`（BSD-2） | 同左（商业闭源无 GPU 主力软编） | `YUV420P`（8-bit）/ `YUV420P10LE`（10-bit）；SVT-AV1 v4+ 在 VBR/CBR 模式下拒绝 `rc_max_rate`/`rc_min_rate`/`rc_buffer_size`，软编器自动跳过这些 VBV 参数以兼容 VBR/CBR |
| **VP9** | `libvpx-vp9`（BSD-3 + 免专利） | 同左 | 8/10-bit `YUV420P`/`YUV420P10LE`；**带 Alpha 时启用双路同步 `libvpx-vp9`**（见 6.3 节） |
| **ProRes** | `prores_ks`（回退 `prores_aw`，LGPL v2.1+） | 同左 | 422 族输出 `YUV422P10LE`；4444/4444 XQ 强制 `prores_ks` 输出 `YUVA444P10LE`（`alpha_bits=16`） |

### 5.3 GPU 导出数据通路：全平台零拷贝直通 vs GPU 回读

`VideoCommitter`（[`export_committers.hpp`](../src/yacut/editor/export_committers.hpp)）根据帧来源、目标尺寸与编码器能力自动分流，**全链路零 `libswscale` 依赖**：

1. **全平台 GPU 零拷贝硬编直通（`export_platform_buffer`）**：
   - 触发条件：源帧为 GPU 纹理 + 目标导出尺寸与草稿 `canvas` 一致 + `!preserve_alpha` + `encoder.accepts_platform_buffer() == true`（`VideoToolboxVideoEncoder` 及 Windows `D3D11VA` / Linux `VA-API` 路径下的 `FFmpegHwVideoEncoder` 均支持）。
   - 执行路径：`VideoCommitter` 将可选 `output_color_lut` 直接传入 `IGpuContext::export_platform_buffer(frame, platform_export_fmt, export_color, output_color_lut)`（ProRes 选 `P210`，10-bit 选 `P010`，8-bit 选 `NV12`）：
     - **Apple**：Metal 计算着色器直接将线性/合成结果（含可选 3D LUT ODT）转换并写入 IOSurface 支撑的 `CVPixelBuffer`（`TextureKind::platform_buffer`），直通 `VTCompressionSessionEncodeFrame`；
     - **Windows**：Vulkan 经 `D3D11VA` NT Handle 导出共享显存表面送入 `FFmpegHwVideoEncoder`；
     - **Linux**：Vulkan 经 `VA-API` DMA-BUF 导出共享显存表面送入 `FFmpegHwVideoEncoder`。
   - 全程零 CPU `memcpy`；若运行期编码器或驱动返回 `unsupported_format`，自动关闭直通并平滑回落至 GPU 回读路径。
2. **GPU 回读路径（软编、Alpha、异尺寸或直通回落场景）**：
   - **同尺寸且 `!preserve_alpha`**：优先调用 `IGpuContext::readback()` 将 GPU 纹理回读为 `NV12`（8-bit）或 `P010`（10-bit / HDR / ProRes），装入复用的 `yuv_pool` 后直接送 `FFmpegHwVideoEncoder` / `FFmpegSoftVideoEncoder` / `VideoToolboxVideoEncoder` / `MediaCodecVideoEncoder`（Android 当前即通过 Vulkan `readback.comp` 回读 `NV12` 送入 `MediaCodecVideoEncoder`）。当携带可选 `BakedColorLut3D` ODT 时，**Metal**（`texture3d`）与 **Vulkan**（`readback.comp` GPU 3D LUT 着色器）均已在 GPU 侧完成 3D LUT ODT 回读。
   - **同尺寸且 `preserve_alpha`（或 YUV 回读不支持）**：回读为 `BGRA8`（`preserve_alpha == true` 时做 Straight Alpha 反预乘并带出 Alpha 通道）。
   - **异尺寸（导出分辨率 != `canvas`）**：GPU 纹理先回读为 `BGRA8`（应用 `output_color_lut` 与 `preserve_alpha`），再经 CPU `resample_bgra_frame`（[`bgra_utils.cpp`](../src/yacut/editor/bgra_utils.cpp)，内置 1:1 `memcpy` 快路径与逐帧预计算 `O(dst_w)` 水平坐标/定点权重 LUT 双线性插值）按 `core::FillMode` 重采样后送编码器。

### 5.4 音频编码后端与纯音频 WAV 直写

- **通用封装路径（`IAudioEncoder`）**：
  - 优先按 `ExportAudioOptions::preferred_backend` 或 `BackendRegistry` 中的 `BackendKind::audio_encoder` 探测平台原生编码器（macOS / iOS AudioToolbox、Windows Media Foundation），不可用（含 Android / Linux 默认路径）且 `allow_software_fallback == true` 时回落纯 LGPL `ffmpeg::AudioEncoder`（[`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp)）。
  - 支持 7 种编码：`aac_lc`（AAC-LC）、`mp3`（`libmp3lame`）、`flac`、`opus`（`libopus`）、`alac`、`pcm_s16le`、`pcm_f32le`。
  - 编码前若采样率或声道布局与 `AudioPipeline` 输出不一致，`AudioCommitter`（[`export_committers.hpp`](../src/yacut/editor/export_committers.hpp)）自动通过 `ffmpeg::SampleConverter` 完成重采样与声道布局映射（含多声道 `core::ChannelLayout` 透传）；若设置了 `ExportAudioOptions::target_lufs`，导出音频链经 [`loudness.hpp`](../src/yacut/core/dsp/loudness.hpp) / [`loudness.cpp`](../src/yacut/core/dsp/loudness.cpp) 执行两遍 ITU-R BS.1770-4 LUFS 响度归一化（Pass 1 计量综合响度，Pass 2 增益补偿 + `true_peak_limit_dbtp` 4× 真峰值砖墙限幅）。
  - **纯音频 MP4/M4A 时间基对齐**：在 [`muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp) 中，纯音频 MP4/M4A 封装会自动将 `movie_timescale` 对齐到音频 `sample_rate`，避免低默认 `movie_timescale` 导致 `elst`（Edit List）时长截断。
- **纯音频 WAV 直写路径（[`export_wav.hpp`](../src/yacut/editor/export_wav.hpp) / [`export_wav.cpp`](../src/yacut/editor/export_wav.cpp)）**：
  - 当 `!video.enabled && has_audio && container.format == "wav"` 时，绕过 `ffmpeg::Muxer` 直接写出标准 RIFF/WAV（支持 `pcm_s16le` 与 `pcm_f32le`，后端名上报 `pcm_wav_s16le` / `pcm_wav_f32le`）。
  - **44 字节 vs 68 字节头自动选择**（`should_use_wav_extensible` / `build_wav_header`）：
    - 1–2 声道且为默认声道掩码：写出 **44 字节标准 RIFF/WAV 头**（`fmt_tag = 1` PCM / `3` IEEE_FLOAT）；
    - >2 声道或指定非默认声道掩码：自动升级为 **68 字节 `WAVEFORMATEXTENSIBLE` 头**（`fmt_tag = 0xFFFE`，写入 `dwChannelMask` 与 PCM/IEEE_FLOAT SubFormat GUID）。
  - **4GB 长度上限**：因采用 32-bit RIFF chunk 尺寸，数据长度受限于 `0xFFFFFFFF - 36`（44B 头）或 `0xFFFFFFFF - 60`（68B 头），超出 4GB 的 **WAV RF64** 尚未实现。

---

## 6. 导出流水线关键机制

### 6.1 空槽全速背压、严格保序与精确有理时间基

1. **视频泵与准入窗口**：
   - `token.context.output_kind = core::OutputKind::export_`，`clock = nullptr`，`late_drop_threshold = 0`（禁用播放态迟到早停与跳帧）；
   - 通过 `core::TokenAdmission` 维持 `kExportAdmissionCapacity = 4` 个并发槽位，多轨解码与合成流水推进；每当 1 帧完成编码提交归还槽位，立即泵入下一帧。
2. **`ExportSink` 保序与 CFR 空隙帧**：
   - 并发窗口内帧可能乱序到达，`ExportSink` 按 `token.context.id` 严格递增排队保序输出；
   - 时间线空白区间自动注入 `canvas` 尺寸的空隙帧（常规导出填不透明黑帧 `0xFF000000`，`preserve_alpha == true` 时填全透明黑帧 `0x00000000`），保证恒定帧率（CFR）总帧数精确一致。
3. **无损有理时间基（`ExportVideoTimeBase`）**：
   - [`video_encoder.hpp`](../src/yacut/hal/video_encoder.hpp) 中的 `compute_export_video_time_base(fps_num, fps_den)` 为任意有理帧率推导 `1 / timescale`（`10000 <= timescale <= INT32_MAX`，防 MP4 `movenc` 私自改写低 timescale）：
     - NTSC（`24000/1001`、`30000/1001`、`60000/1001`）→ `1/24000`、`1/30000`、`1/60000`，每帧精确 `1001` ticks；
     - 整数帧率（`24 / 25 / 30 / 50 / 60 / 120`）→ `1/24000 .. 1/120000`，每帧精确 `1000` ticks。
   - `VideoCommitter` 按 `pts_ticks = token.context.id * video_tb.ticks_per_frame` 调用 `IVideoEncoder::submit_frame_ticks()`，避免纳秒往返舍入误差；编码包透传 `raw_pts / raw_dts / raw_duration / time_base` 至 `ffmpeg::Muxer`，并按同流 DTS 严格递增校验（兼容 B 帧重排）。

### 6.2 HDR 10-bit（PQ / HLG）与 `mdcv` / `clli` 元数据闭环

- **色彩空间与位深**：设置 `ExportVideoOptions::color` 为 `bt2020` + `pq`（HDR10）或 `hlg` + `bt2020_ncl` + `limited` + `BitDepth::bit10`（HEVC 可配合 `VideoProfile::hevc_main10`），配合 `EditorConfig::working_color_space = WorkingColorSpace::bt2020_hdr`（或 `aces_cg`）在 `RGBA16F` 线性空间完成无裁切合成。
- **静态元数据写回**：`ExportVideoOptions::hdr_metadata`（`hal::HdrStaticMetadata`）经 `VideoEncoderConfig` → `VideoStreamParams` 透传至 [`muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp) 的 `attach_hdr_static_metadata()`，自动写入：
  - `AV_PKT_DATA_MASTERING_DISPLAY_METADATA`（`mdcv`，SMPTE ST 2086，含原色坐标、D65 白点与最大/最小亮度）；
  - `AV_PKT_DATA_CONTENT_LIGHT_LEVEL`（`clli`，`MaxCLL` / `MaxFALL`）。
- 编码器同步将 `color_primaries / color_trc / colorspace / color_range` 写入码流 VUI 与容器 `colr (nclx)` box，防止播放器偏色。

### 6.3 带 Alpha 透明通道视频导出

当设置 `ExportVideoOptions::preserve_alpha = true`（或 `profile` 为 `prores_4444` / `prores_4444_xq` 时自动开启）：

- 导出期将 `EditorRuntime::clear_transparent_canvas` 置为 `true`（RAII 守卫退出自动复位），空白底色与 CFR 空隙帧均保持透明，输出帧标记 `AlphaMode::straight` 并执行反预乘。
- 支持三条真实编码与封装路径：
  1. **Apple ProRes 4444 / 4444 XQ（`.mov`）**：macOS 优先 VideoToolbox 硬编（`'ap4h'`/`'ap4x'`，`kCVPixelFormatType_32BGRA`），Win/Linux 与回落路径走 `prores_ks`（`YUVA444P10LE`、`alpha_bits=16`），`Muxer` 写入 `ap4h`/`ap4x` codec tag；
  2. **WebM / MKV VP9 Alpha（`.webm` / `.mkv`）**：[`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp) 开启双路同步 `libvpx-vp9`（主色 `YUV420P` + 辅全范围灰度 Alpha `YUV420P` `crf=14`，关闭 `auto-alt-ref` 与 `lag-in-frames` 保证 1:1 帧序与关键帧对齐），将每帧 Alpha 包封装为 8 字节大端 `BlockAddID=1` 的 `AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL` side data，`Muxer` 同时在流元数据写入 `alpha_mode=1`；
  3. **macOS HEVC with Alpha（`.mov`）**：[`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp) 使用 `kCMVideoCodecType_HEVCWithAlpha`（`'muxa'`）+ `kCVPixelFormatType_32BGRA` + `TargetQualityForAlpha=0.85`，`Muxer` 写入 `hvc1` tag。

### 6.4 音视频步进协同、编码排空与 `.part` 原子落盘

1. **有界交错水位**：
   - 视频每提交一帧，驱动同步调用 `pump_audio_until(min(export_out, cur_vpts + 200ms))`，以 `kExportAudioBlockFrames = 1024` 样本/块拉取并编码音频（非尾部冲刷前不提交不足 1024 样本的零头，满足 AAC 非末帧约束），使 `ffmpeg::Muxer`（`interleave = true`）内部交错队列始终有界。
   - 视频与音频压缩包通过同一 `std::mutex mux_mutex` 串行提交给 `Muxer::submit_packet`。
2. **尾部排空与原子替换**：
   - 写入阶段始终在 `output_path` 同父目录下创建唯一临时文件 `<output_path>.mf_<seq>.part`，由 `StagedFileGuard` RAII 守卫托管。
   - 提交顺序严格为：补齐剩余尾部音频（`flush_tail = true`）→ `video_encoder->flush()` 并排空至 `container_eof` → `audio_encoder->flush()` 并排空 → 卸下导出 Sink → `muxer.write_trailer()`（MP4/MOV/M4A 启用 `fast_start` 时执行 `movflags=+faststart` 前置 `moov`）→ **`muxer.close()` 先行释放文件句柄**（避免 Windows `ERROR_SHARING_VIOLATION`）→ `core::atomic_replace_file(staged_path, output_path)` 原子覆盖目标文件 → `staged_guard.disarm()` → 发出 `ExportState::completed` 与 `progress = 1.0`。
   - 取消（`cancel()`）或任意阶段失败时，先 `abort_in_flight` 并等待全部在途视频 Token 归零，关闭文件句柄后由 `StagedFileGuard` 删除 `.part` 文件，原目标路径保持完好。

### 6.5 草稿 `canvas` 恒定渲染、分辨率推导与统一 `FillMode`

- 离屏渲染器始终固定以草稿 `canvas` 尺寸出图；预览 `VideoSurface` 与导出异尺寸重采样共用 [`present_geometry.hpp`](../src/yacut/core/present_geometry.hpp) 中的 `core::FillMode`（`aspect_fit` 默认、`aspect_fill`、`stretch`）与 `PresentMapping{src, dst}`。
- `ExportVideoOptions` 以 `(width, height, resolution_preset, fill_mode)` 描述输出分辨率，UI/CLI 可直接设置 `resolution_preset` 或调用 `resolve_export_size(ResolutionPreset, canvas_w, canvas_h)` 将 `480p / 720p / 1080p / 1440p / 4K` 折算为偶数宽高：
  - `width == 0 && height == 0`：按 `resolution_preset` 短边对齐草稿 `canvas` 宽高比（默认 `match_canvas` 沿用 `canvas` 宽高并向偶数对齐 `>= 2`）；
  - 单边为 0：按 `canvas` 比例推算另一边并向最近偶数取整（显式边须为 `>= 2` 的偶数）；
  - 双边 > 0：双边均须为 `>= 2` 的偶数，比例不符时按 `fill_mode` 重采样。

### 6.6 有理帧率（`RationalFps`）与 `EditorRuntime::fps`

- [`rational_fps.hpp`](../src/yacut/core/runtime/rational_fps.hpp) 定义 `core::RationalFps{num, den}`（内置 `fps_24 / 25 / 30 / 50 / 60` 与 `ntsc_23_976 / 29_97 / 59_94`），由 `RationalFps::timestamp()` 按商余分解精确计算 $t(n) = \lfloor n \cdot \text{den} \cdot 10^9 / \text{num} \rfloor$。
- `EditorConfig::fps` 持有编辑器默认有理帧率（默认 `{30, 1}`，随 `clone()` 继承）；`PlayerConfig::fps` 与 `ExportVideoOptions::fps` 均为 `std::optional<core::RationalFps>`：为空时沿用 `EditorConfig::fps`，显式指定时在 `attach` / `retarget` 静默点赋值 `runtime_->fps = target_fps` 切换，无需重建共享解码器，天然完成 CFR 升帧复帧（Frame Hold）与降帧抽帧（Frame Drop）。

### 6.7 后台暂停与断点续导（Segment-Checkpoint Export）

面向移动端退后台 / 锁屏 / 低内存强杀与长任务断点恢复，[`export_checkpoint.hpp`](../src/yacut/editor/export_checkpoint.hpp) / [`export_checkpoint.cpp`](../src/yacut/editor/export_checkpoint.cpp)、[`export_remux.hpp`](../src/yacut/editor/export_remux.hpp) / [`export_remux.cpp`](../src/yacut/editor/export_remux.cpp) 与 [`exporter.cpp`](../src/yacut/editor/exporter.cpp) 完整实现了 **Segment-Checkpoint 断点续导**：

1. **未中断单段零拷贝快路径（0 额外开销）**：
   - 常规 `start()` 仍走 `run_muxed_export()` / `run_wav_export()`，直接将音视频写入 `<output_path>.mf_<seq>.part` 并在尾部 `atomic_replace_file` 原子替换成片，**零 PCM 暂存、零二次 Remux、零额外磁盘拷贝**。
2. **安全暂停与封口（`pause_and_checkpoint()` → `ExportState::paused`）**：
   - 运行期间调用 `YACutExporter::pause_and_checkpoint()`（禁止在进度回调内自调，内部检测 `worker_id_ == this_thread::get_id()` 返回 `invalid_argument`），置位 `pause_requested_` 与 `stop_requested_`（不置 `cancel_requested_`）并经 `join_worker()` 等待导出线程收束；
   - 导出线程不再强行 `abort` 已入准入槽的在途视频 Token（最多 4 帧），而是等其保序提交完毕后依次执行 `video_encoder->flush()` → 卸下导出 Sink → `muxer.write_trailer()` → `muxer.close()` → 立即销毁 `video_encoder` / `audio_encoder`；
   - 首段视频封口后原子移入同目录隐藏暂存目录 `.<filename>.yacut_resume/seg_000.<ext>`（由 `detail::make_resume_staging_dir()` 推导，中间分段关闭 `fast_start`），并将状态置为 `ExportState::paused` 返回可持久化的 `ExportCheckpoint`（支持 `to_json()` / `from_json()` 跨进程落盘）；不再续导时可调用 `YACutExporter::discard_checkpoint()` 安全清理暂存目录（绝不触碰 `output_path`）。
3. **无损 PCM 中间音频 + 单次连续编码（彻底消除 AAC Priming 拼接缝）**：
   - 续导进入 `run_resumed_segmented_export()` 后，视频分段仅封装单视频流（强制 `closed_gop = true`，每段局部 `token.context.id` 从 0 递增写入 `seg_001.*`、`seg_002.*`...）；
   - 音频经 `PcmStagingCommitter` 按管线原生交错 `float32` 无损追加至 `staging_dir/audio.pcm`（不跨段保存重采样器、限幅器或 AAC priming 状态）；
   - 全部分段完成后，[`export_remux.cpp`](../src/yacut/editor/export_remux.cpp) 的 `remux_export_segments()` 对全部视频分段执行 **包级零重编 Stream Copy**（`scan_video_segments()` 提取首段 `parameter_sets`/`extradata` 并计算全局 B 帧 DTS 下界 `global_min_slack_ticks`，按 `ExportVideoTimeBase` 累加 `seg.start_frame + local_frame_indices` 保证跨段 PTS/DTS 严格单调），同时由 `ContinuousPcmAudioEncoder` 从 `audio.pcm` 连续完成重采样、响度归一化与单次连续编码并按 200ms 交错水位封装（含软字幕与最终 `fast_start`）；纯音频 WAV 断点续导走 `finalize_wav_from_pcm()` 直接输出 44B/68B WAV。完成后原子替换目标文件并自动清理 `staging_dir`。
4. **两遍 LUFS `measured_lufs` 缓存**：
   - 开启 `ExportAudioOptions::target_lufs` 时，Pass 1 测得的综合响度保存在 `ExportCheckpoint::measured_lufs`（纯静音 `core::kSilenceLufs` 序列化为 `"-inf"`）；若在 Pass 2 阶段暂停并续导，`run_resumed_segmented_export()` 直接调用 `detail::build_loudness_plan_from_measured()` 跳过 Pass 1，保证全片响度增益与真峰值限幅完全一致。
5. **崩溃残留 `audio.pcm` 幂等截断**：
   - 若上次续导中途因进程崩溃或系统 Jetsam 强杀导致 `audio.pcm` 尾部多写了尚未写入新断点的孤儿字节，`validate_checkpoint_locked()` 允许 `actual_bytes >= expected_bytes`（仅当 `actual_bytes < expected_bytes` 时判定损坏返回 `container_read_failed`）；进入 `run_resumed_segmented_export()` 追加前，自动调用 `std::filesystem::resize_file(audio_pcm_path, expected_bytes, ec)` 并 `seekp(expected_bytes)` 截断回 `audio_pcm_frames * audio_src_fmt.channel_count * sizeof(float)`，确保任意次崩溃重试严格幂等、音频无重复段。
6. **`yacut-export-checkpoint-v2` 整份草稿与外部文件元数据指纹校验**：
   - `detail::compute_draft_context_hash()`（`yacut-draft-context-v1`）对规范化整份草稿 `draft::serialize_draft(document_, -1)`、编辑器 `working_precision` / `working_color_space` / `ColorManagementConfig` / `resource_root` 及已排序的 `registered_effect_packages`（`id / local_path / sha256`）计算 SHA-256；空闲或暂停态发生 L1 参数热更或特效包注册变更时，`YACutEditor` 会通过 `YACutExporter::update_draft_context()` 同步更新；
   - `detail::compute_export_fingerprint()`（`yacut-export-checkpoint-v2`）合并上述 `draft_context_hash`、导出区间/画布/总时长、完整 `ExportConfig`（容器/视频/音频/字幕）以及排序去重后的全部外部引用文件元数据（媒体素材、字体、字幕、`.yafx` 包、IDT LUT、OCIO/创意 LUT 的 **存在性 + `size` + `mtime`**）生成最终 SHA-256。`start_from_checkpoint()` 启动前同步比对指纹、配置快照与磁盘分段完整性，任何不匹配立即返回错误码。

---

## 7. 跨平台码控映射与实际 C++ 接口

### 7.1 跨平台码控与编码参数映射表

| 参数维度 | `hal::VideoEncoderConfig` 字段 | `FFmpegSoftVideoEncoder` | `FFmpegHwVideoEncoder`（NVENC / QSV / AMF / MF / VA-API / V4L2） | Apple `VideoToolboxVideoEncoder` | Android `MediaCodecVideoEncoder` |
| --- | --- | --- | --- | --- | --- |
| **自动档位** | `preset_auto` + `quality_preset`（`bitrate > 0` 时自动切 `vbr`） | 支持 CRF 的编码器映射等效 CRF（如 H.264 `28/23/19/15`、AV1 `45/36/30/24`、VP9 `40/32/26/18`）；OpenH264 走自动码率估算 | NVENC `rc=vbr`+`cq`；QSV `global_quality`；AMF `cqp`；MF `rate_control=quality`；VA-API `CQP`；V4L2 走 `bit_rate` | `kVTCompressionPropertyKey_Quality`（`0.35 / 0.55 / 0.72 / 0.88`），不支持时回落 `AverageBitRate` | `bitrate-mode = VBR (1)` + `estimate_auto_video_bitrate()` |
| **恒定画质** | `constant_quality`（`quality` $\in [0, 1]$） | 线性映射 CRF（H.264/HEVC/AV1/VP9） | 映射 `qp`（14..42）至各厂商 CQ/CQP/Quality | `kVTCompressionPropertyKey_Quality`（回落 `AverageBitRate`） | `bitrate-mode = CQ (0)` |
| **可变码率** | `vbr`（`bitrate` + `max_bitrate`，默认 1.5×） | `bit_rate` + `rc_max_rate` + `rc_buffer_size`（`libsvtav1` 仅设 `bit_rate`，兼容 SVT-AV1 v4+） | NVENC `rc=vbr`、QSV `bit_rate`/`rc_max_rate`、AMF `vbr_peak`、MF `u_vbr`、VA-API `VBR` | `AverageBitRate` + `DataRateLimits`（1s 窗口峰值） | `bitrate-mode = VBR (1)` + `bitrate` |
| **恒定码率** | `cbr`（`bitrate`） | `bit_rate = rc_min_rate = rc_max_rate` + VBV（`libsvtav1` 仅设 `bit_rate`） | NVENC/AMF/MF/VA-API 各自 `cbr` 模式 + 峰值约束 | `AverageBitRate` + 等值 `DataRateLimits` | `bitrate-mode = CBR (2)` + `bitrate` |
| **速度预设** | `speed_preset`（`fast / balanced / quality`） | x264/x265 `veryfast/medium/slow`；SVT-AV1 `10/8/6`；VP9 `cpu-used 6/4/2` | NVENC `p1/p4/p6`；QSV `veryfast/medium/slow`；AMF `speed/balanced/quality` | `RealTime = false`（离线高质量模式） | 沿用设备默认硬编配置 |
| **GOP / 全 I 帧** | `keyframe_interval`（`0` = All-Intra）、`max_b_frames`、`closed_gop` | `gop_size`、`max_b_frames`、`+cgop`（ProRes 全 I 帧；OpenH264 & VP9 Alpha 禁 B 帧） | 同左（V4L2 M2M 强制禁 B 帧） | `MaxKeyFrameInterval` + `AllowOpenGOP=false`（H.264 走 IPPP，HEVC 按配置允许重排） | `i-frame-interval`（秒，`0` 为全 I 帧） |
| **色彩与 HDR** | `input_color` + `hdr_metadata` | 写入 VUI + `Muxer` `colr`/`mdcv`/`clli` | 同左（10-bit 走 `P010LE`） | 写入 `VTCompression` ColorPrimaries/Transfer/YCbCrMatrix + `Muxer` `mdcv`/`clli` | 写入 `color-standard` / `color-transfer` / `color-range`（8-bit）+ `Muxer` `colr` |
| **流式秒开** | `MuxOptions::fast_start` | `movflags=+faststart`（对 `mp4`/`mov`/`m4a` 生效） | 同左 | 同左 | 同左 |

### 7.2 实际导出接口摘要（与头文件完全一致）

以下类型分别定义于 [video_encoder.hpp](../src/yacut/hal/video_encoder.hpp)、[exporter.hpp](../src/yacut/editor/exporter.hpp)、[export_checkpoint.hpp](../src/yacut/editor/export_checkpoint.hpp)、[editor.hpp](../src/yacut/editor/editor.hpp) 与 [player.hpp](../src/yacut/editor/player.hpp)：

```cpp
namespace yacut::hal {

enum class VideoCodec : std::uint8_t { h264 = 0, hevc, av1, vp9, prores };
enum class VideoQualityPreset : std::uint8_t { low = 0, standard, high, ultra };
enum class VideoRateControlMode : std::uint8_t { preset_auto = 0, constant_quality, vbr, cbr };
enum class EncoderSpeedPreset : std::uint8_t { fast = 0, balanced, quality };
enum class VideoProfile : std::uint8_t {
  auto_select = 0,
  h264_baseline, h264_main, h264_high,
  hevc_main, hevc_main10,
  prores_proxy, prores_lt, prores_422, prores_422_hq, prores_4444, prores_4444_xq,
};

}  // namespace yacut::hal

namespace yacut::editor {

enum class ResolutionPreset : std::uint8_t {
  match_canvas = 0, p480, p720, p1080, p1440_2k, p2160_4k,
};

struct ExportSize { std::uint32_t width = 0; std::uint32_t height = 0; };
ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept;

struct VideoRateControl {
  hal::VideoRateControlMode mode = hal::VideoRateControlMode::preset_auto;
  hal::VideoQualityPreset quality_preset = hal::VideoQualityPreset::high;
  float quality = 0.8F;
  std::uint64_t target_bitrate_bps = 0;
  std::uint64_t max_bitrate_bps = 0;
};

struct ExportVideoOptions {
  bool enabled = true;
  hal::VideoCodec codec = hal::VideoCodec::h264;
  hal::VideoProfile profile = hal::VideoProfile::auto_select;
  hal::EncoderSpeedPreset speed_preset = hal::EncoderSpeedPreset::balanced;

  std::uint32_t width = 0;
  std::uint32_t height = 0;
  ResolutionPreset resolution_preset = ResolutionPreset::match_canvas;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  std::optional<core::RationalFps> fps = std::nullopt;  // 为空时沿用 EditorConfig::fps

  VideoRateControl rate_control{};
  std::chrono::milliseconds keyframe_interval{2000};
  int max_b_frames = -1;
  bool closed_gop = true;

  hal::ColorInfo color{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                       hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                       hal::BitDepth::bit8};
  std::optional<hal::HdrStaticMetadata> hdr_metadata;  // 写入容器 mdcv / clli
  bool preserve_alpha = false;  // ProRes 4444/XQ .mov、VP9 Alpha .webm/.mkv、macOS HEVC Alpha .mov

  std::string preferred_backend;
  bool allow_software_fallback = true;
};

enum class AudioExportCodec : std::uint8_t {
  aac_lc = 0, mp3, pcm_s16le, pcm_f32le, flac, opus, alac,
};

struct ExportAudioOptions {
  bool enabled = true;
  AudioExportCodec codec = AudioExportCodec::aac_lc;
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  core::ChannelLayout channel_layout{};
  std::uint32_t bitrate_bps = 192000;
  std::optional<float> target_lufs;
  float true_peak_limit_dbtp = -1.0F;
  std::string preferred_backend;
  bool allow_software_fallback = true;
};

struct ExportContainerOptions {
  std::string format = "mp4";  // "mp4" / "mov" / "mkv" / "webm" / "m4a" / "mp3" / "wav"
  bool fast_start = true;      // 对 mp4 / mov / m4a 启用 +faststart
  std::vector<std::pair<std::string, std::string>> metadata;
};

enum class SubtitleExportMode : std::uint8_t { burn_in = 0, soft_mux, none };
enum class SubtitleSoftCodec : std::uint8_t { auto_select = 0, mov_text, subrip, ass, webvtt };
enum class SubtitleSidecarFormat : std::uint8_t { none = 0, srt, vtt, ass };

struct ExportSubtitleOptions {
  SubtitleExportMode mode = SubtitleExportMode::burn_in;
  SubtitleSoftCodec soft_codec = SubtitleSoftCodec::auto_select;
  SubtitleSidecarFormat sidecar_format = SubtitleSidecarFormat::none;
  std::vector<std::string> track_ids;
};
// 注：ProRes 影视母版预设（master_prores_422_hq / master_prores_4444_alpha）与
// audio_master_wav 默认设置 subtitle.mode = none + sidecar_format = srt，
// 以输出无烧录干净母版并自动旁挂 .srt 字幕文件。

struct ExportConfig {
  std::string output_path;
  ExportContainerOptions container{};
  ExportVideoOptions video{};
  ExportAudioOptions audio{};
  ExportSubtitleOptions subtitle{};
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};  // <= 0 表示导出至草稿 duration()
};

enum class ExportState : std::uint8_t { idle = 0, running, completed, cancelled, failed, paused };

struct ExportSnapshot {
  ExportState state = ExportState::idle;
  std::uint64_t committed_frames = 0;
  std::uint64_t total_frames = 0;
  std::uint64_t bytes_written = 0;
  std::chrono::nanoseconds exported_pts{0};
  std::chrono::nanoseconds export_duration{0};
  std::chrono::nanoseconds draft_duration{0};
  double progress = 0.0;
  std::string active_video_backend;
  std::string active_audio_backend;
  core::Status error{};
};

struct ExportCheckpoint {
  static constexpr std::uint32_t kCurrentSchemaVersion = 1;
  std::uint32_t schema_version = kCurrentSchemaVersion;
  std::string output_path;
  std::string staging_dir;
  std::string draft_fingerprint;
  ExportCheckpointConfig config{};
  std::uint64_t next_video_frame_index = 0;
  std::uint64_t total_video_frames = 0;
  std::int64_t next_audio_sample = 0;
  std::uint64_t audio_pcm_frames = 0;
  std::optional<double> measured_lufs;
  std::vector<std::string> segment_paths;
  std::vector<std::uint64_t> segment_frame_counts;
  std::string audio_pcm_path;
  std::chrono::nanoseconds export_in{0};
  std::chrono::nanoseconds export_out{0};

  bool valid() const noexcept;
  std::string to_json() const;
  static core::Expected<ExportCheckpoint> from_json(std::string_view json_text);
};

class YACutExporter {
 public:
  using ProgressCallback = std::function<void(const ExportSnapshot&)>;
  void set_progress_callback(ProgressCallback callback);
  core::Status start(ProgressCallback on_progress = {});
  core::Status cancel();
  core::Expected<ExportCheckpoint> pause_and_checkpoint();
  core::Status start_from_checkpoint(const ExportCheckpoint& checkpoint,
                                     ProgressCallback on_progress = {});
  static void discard_checkpoint(const ExportCheckpoint& checkpoint) noexcept;
  core::Status wait();
  ExportSnapshot snapshot() const;
  bool active() const noexcept;
  bool running() const noexcept;
};

struct PlayerConfig {
  std::optional<core::RationalFps> fps = std::nullopt;
  core::FillMode fill_mode = core::FillMode::aspect_fit;
  float preview_scale = 1.0F;
  bool allow_silent_audio_fallback = true;
};

struct EditorConfig {
  std::string resource_root;
  std::shared_ptr<draft::AssetOpener> asset_opener;
  core::RationalFps fps{30, 1};
  std::chrono::milliseconds drain_timeout{2000};
  std::chrono::milliseconds refresh_timeout{2000};
  std::size_t decode_session_soft_limit =
      core::memory_profile() == core::MemoryProfile::desktop ? 0U : 12U;
  bool prefer_gpu = true;
  std::string preferred_renderer{};
  WorkingPrecision working_precision = WorkingPrecision::auto_detect;
  WorkingColorSpace working_color_space = WorkingColorSpace::bt709_sdr;
  core::ColorManagementConfig color_management{};
};
}  // namespace yacut::editor
```

---

## 8. 当前未实现与后续演进边界

以下能力尚未纳入当前实现，留待后续专项演进（注：**断点续导与分段导出**与**两遍 LUFS 响度归一化**均已落地，分别见第 6.7 节与第 5.4 节）：

1. **Windows / Linux GPU 零拷贝硬编宿主机回归与 NVENC 原生外部显存直通**：Apple（Metal → IOSurface `CVPixelBuffer` → VideoToolbox）、Windows（Vulkan → `D3D11VA` NT Handle → `FFmpegHwVideoEncoder`）与 Linux（Vulkan → `VA-API` DMA-BUF → `FFmpegHwVideoEncoder`）的 GPU 零拷贝硬编直通及 Vulkan GPU 3D LUT ODT 回读（`readback.comp`）均已落地代码；Windows / Linux 零拷贝直通路径待对应宿主机实机回归验证。
2. **WAV RF64（>4GB 超大 WAV 文件）**：[`export_wav.cpp`](../src/yacut/editor/export_wav.cpp) 当前仅写出标准 32-bit RIFF 头（44B / 68B），单文件数据区受限于 4GB；超过 4GB 的 RF64/ds64 扩展头待后续补齐。
3. **移动端进阶硬编与异尺寸 GPU 缩放**：Android `MediaCodecVideoEncoder`（8-bit H.264/HEVC，经 GPU `NV12` 回读送编）已落地，而 Android `AHardwareBuffer` / `Surface` 零拷贝直通硬编、Android 10-bit HDR 硬编与 **鸿蒙 NEXT `AVCodec Kit`** 编码后端尚未落地；当导出分辨率与 `canvas` 比例不一致时，当前先回读 `BGRA8` 再在 CPU 上执行 `resample_bgra_frame`（同宽高比降采样如 4K → 1080p 已通过管线渲染分辨率覆写直通零拷贝硬编），异比例 GPU 端直接缩放后直出 YUV/IOSurface/AHardwareBuffer 待后续下沉。
