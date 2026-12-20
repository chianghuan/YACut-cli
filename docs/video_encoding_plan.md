# YACut.CLI 视频编码补全与许可分流计划

> **状态**：阶段 1–3 及阶段 4（Apple 导出零回读直通 + Win/Linux 解码与编码外部显存零拷贝 + Alpha 透明视频编码 + 10-bit HDR `P010`/`mdcv`/`clli`/BT.2020 NCL 闭环）已落地（macOS arm64 已完成实机全量单测与压测回归；Windows / Linux 实机回归待宿主执行；对接 `ISSUE-22` 与 [`media_format_support_matrix.md`](media_format_support_matrix.md)）
> **核心原则**：出于**编解码器代码许可证（GPL/LGPL 边界）与音视频标准专利池（H.264/HEVC 等商业专利授权）合规考虑**，坚持硬编优先（由 OS/设备承担专利）、嵌入式 V4L2 M2M 优先于软编、开源/商业闭源通过 `YACUT_ALLOW_GPL_CODECS` 严格许可分流，并延续零 `libswscale` 架构（直接消费 GPU 侧输出的 `NV12` / `P010` 或零拷贝硬件缓冲）。

---

## 一、全平台视频编码器优先级矩阵

所有编码后端均注册到 `BackendRegistry` 并实现统一 `IVideoEncoder` 契约；导出建图时按优先级依次探测并调用 `configure()`，硬件不可用或驱动不支持对应规格（如 10-bit / 4K / AV1）时自动平滑回落下一级。

| 平台 | H.264 (AVC) 优先级 | H.265 (HEVC) 优先级 | AV1 优先级 | VP9 / ProRes 优先级 |
| --- | --- | --- | --- | --- |
| **macOS / iOS** | `VideoToolbox` → 软编 | `VideoToolbox`（含 macOS HEVC Alpha `'muxa'`）→ 软编 | `VideoToolbox`（M3+ 探测）→ `SVT-AV1` | VP9: `libvpx-vp9`（含双流 Alpha）；ProRes: `VideoToolbox`（422/HQ/LT/Proxy + 4444/4444 XQ Alpha）→ `prores_ks` |
| **Windows PC** | `h264_nvenc` → `h264_qsv` → `h264_amf` → `h264_mf` → 软编 | `hevc_nvenc` → `hevc_qsv` → `hevc_amf` → `hevc_mf` → 软编 | `av1_nvenc` → `av1_qsv` → `av1_amf` → `av1_mf` → `SVT-AV1` | VP9: `vp9_qsv` → `libvpx-vp9`；ProRes: `prores_ks` |
| **Linux（桌面 + 嵌入式）** | `h264_nvenc` → `h264_vaapi` → **`h264_v4l2m2m`** → 软编 | `hevc_nvenc` → `hevc_vaapi` → **`hevc_v4l2m2m`** → 软编 | `av1_nvenc` → `av1_vaapi` → `SVT-AV1` | VP9: `vp9_vaapi` → `vp9_qsv` → `libvpx-vp9`；ProRes: `prores_ks` |
| **Android / 鸿蒙 NEXT** | `AMediaCodec` / `AVCodec Kit` → 软编 | 同左 | 硬件（Android 14+）→ `SVT-AV1` | VP9: 硬件/`libvpx-vp9`；ProRes: `prores_ks` |

### 硬件引擎说明
- **NVIDIA — NVENC**：独立硬件编码硅片，通过驱动自带 `nvEncodeAPI64.dll` / `libnvidia-encode.so` 运行时动态加载，不依赖 CUDA 渲染算力，覆盖 H.264 / HEVC（8 & 10-bit）/ AV1。
- **Intel — QSV（oneVPL）**：Intel 核显与 Arc 独显硬件编码引擎，功耗低、笔记本与办公 PC 覆盖率极高。
- **AMD — AMF（底层 VCN/VCE）**：AMD 独显与核显硬件编码引擎，通过驱动 `amfrt64.dll` 动态加载。
- **Windows Media Foundation（`*_mf`）**：微软系统统一硬编层，作为 ARM Windows（高通等）或驱动无原生 SDK 时的通用硬编兜底。
- **Linux VA-API（`*_vaapi`）**：Intel + AMD（Mesa）在 Linux 桌面端的统一硬编标准，支持 DMA-BUF。
- **Linux V4L2 M2M（`*_v4l2m2m`）**：面向 ARM Linux / 树莓派 / RK3588 等嵌入式 SoC，优先级严格高于 CPU 软编。

---

## 二、软编许可分流策略（开源 vs 商业闭源）

通过 CMake 编译期开关 `YACUT_ALLOW_GPL_CODECS`（开发默认 `ON`，**商业闭源发版必须 `-DYACUT_ALLOW_GPL_CODECS=OFF`**）控制软编候选集：

| 构建模式 | H.264 软编兜底 | H.265 软编兜底 | AV1 软编（主力） | 合规口径 |
| --- | --- | --- | --- | --- |
| **开源 / 开发构建** (`YACUT_ALLOW_GPL_CODECS=ON`) | `libx264` → `libopenh264` | `libx265` | `libsvtav1` | 允许 GPL v2（仅限 AGPL/GPL 开源分发或本地开发） |
| **商业闭源构建** (`YACUT_ALLOW_GPL_CODECS=OFF`) | **`libopenh264`**（BSD-2） | ❌ **显式拒绝**（无硬编时返回不支持，引导改用 AV1 或 H.264） | **`libsvtav1`**（BSD-3 Clear + 免专利费） | 严格零 GPL 依赖；无 GPU 机器以 **SVT-AV1** 为主力，**OpenH264** 作 H.264 兼容兜底 |

> **代码级防误用**：当 `YACUT_ALLOW_GPL_CODECS=OFF` 时，`soft_video_encoder.cpp` 不得编译或查找 `libx264` / `libx265` 编码器名称；即使宿主机装有含 GPL 的系统 FFmpeg，商业构建也不会触碰 GPL 编码路径。

---

## 三、分阶段实施路线

### 阶段 1：扩展 `VideoCodec` 与许可分流软编（✅ 已完成）
- `src/yacut/hal/video_encoder.hpp` 新增 `VideoCodec::{av1, vp9, prores}`、`VideoProfile::prores_*`、`VideoEncoderBackend`（`BackendKind::encoder`）、`VideoStreamParams::extradata` 与 `IVideoEncoder::backend_name()`。
- 顶层 `CMakeLists.txt` 新增 `option(YACUT_ALLOW_GPL_CODECS ...)` 并透传宏定义至 `yacut_ffmpeg`。
- [`src/yacut/ffmpeg/soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp)：
  - 接入 `libsvtav1`（回退 `libaom-av1`）、`libopenh264`、`libvpx-vp9`（8/10-bit 及双流同步 VP9 Alpha + Matroska `BlockAdditional` side data）与 `prores_ks`（422 族 `YUV422P10LE` 及 4444/4444 XQ `YUVA444P10LE` 带 Alpha）；
  - 按 `YACUT_ALLOW_GPL_CODECS` 与 `SoftVideoEncoderOptions::allow_gpl_codecs` 隔离 `libx264` / `libx265`；
  - 继续直接消费上游 `NV12` / `P010`（纯 C++ 转换，零 `libswscale`）。
- [`src/yacut/ffmpeg/muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp) 已开放 AV1（MP4/MKV/WebM）、VP9（WebM/MKV）、ProRes（MOV 四字符 tag）与 MP3 封装并通过往返单测。

### 阶段 2：FFmpeg 统一硬件视频编码后端（Windows + Linux + 嵌入式）（✅ 已完成）
- 新增 [`src/yacut/ffmpeg/hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)（注册至 Windows / Linux `BackendRegistry`，优先级高于软编）：
  - Windows 探测顺序：`nvenc` → `qsv`（含 `vp9_qsv`）→ `amf` → `mf`；
  - Linux 探测顺序：`nvenc` → `vaapi`（含 `vp9_vaapi` 与 `AVHWFramesContext` 自动上传）→ `v4l2m2m`；
- 直接接收 GPU 回读后的 `NV12`（8-bit）与 `P010`（10-bit），统一抽象码控、GOP 与色彩元数据写入；全候选不可用时返回 `unsupported_format` 自动回落软编。

### 阶段 3：Apple 原生 `VideoToolboxVideoEncoder`（✅ 已完成并实机通过）
- 新增 [`src/yacut/platform/apple/videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp)，注册于 `register_apple_backends` 最高优先级：
  - 支持 H.264 / HEVC（8-bit & 10-bit Main10，以及 macOS **HEVC with Alpha** `'muxa'`）/ **Apple ProRes（422 / 422 HQ / LT / Proxy 10-bit P210，以及 4444 / 4444 XQ 带 Alpha）**/ AV1（M3+ 硬件探测，不支持时自动回落 `SVT-AV1`）；VP9 显式返回不支持交由上层回落 `libvpx-vp9`（含双流 VP9 Alpha + Matroska `BlockAdditional`）；
  - `configure()` 内完成参数集探测与 `avcC`/`hvcC` 提取，支持 `NV12` / `P010` / `P210` / `BGRA8` / `RGBA8` 输入，已在 macOS arm64 实机通过全量往返与 `YACutExporter` 自动选路单测。

### 阶段 4：硬件零拷贝直通与 10-bit HDR 闭环（✅ Apple 实机通过，Win/Linux 解码与编码零拷贝均已落地待宿主机回归）
- **macOS / iOS（✅ 已实机验证）**：`Metal Texture` → Compute 直写池化 `IOSurface` / `CVPixelBuffer`（`NV12`/`P010`/`P210`）→ `VTCompressionSessionEncodeFrame` 零回读直通，并打通 `WorkingColorSpace::bt2020_hdr` + `Muxer` `mdcv`/`clli` 写盘。
- **Windows（✅ 解码与编码零拷贝均已落地，待宿主实机回归）**：解码侧 D3D11VA `IDXGIResource1` NT 共享句柄 → `Vulkan VK_KHR_external_memory_win32` 零拷贝导入；编码侧 `Vulkan` → D3D11 NT Handle → `AV_PIX_FMT_D3D11` 零拷贝直通 `FFmpegHwVideoEncoder`（均支持自动回落 CPU 拷贝）。
- **Linux（✅ 解码与编码零拷贝均已落地，待宿主实机回归）**：解码侧 VA-API `AV_PIX_FMT_DRM_PRIME` DMA-BUF → `Vulkan VK_EXT_external_memory_dma_buf` 零拷贝导入；编码侧 `Vulkan` → DMA-BUF → `AV_PIX_FMT_VAAPI` 零拷贝直通 `FFmpegHwVideoEncoder`（均支持自动回落 CPU 拷贝）。

---

## 四、商用打包如何管理分流与彻底去除 `libx264` / `libx265` 依赖

> **关键前提**：`libx264` / `libx265` 是被编译进 FFmpeg `libavcodec` 动态库里的。只要随商业产品分发的 `avcodec` 是在 `--enable-gpl --enable-libx264` 下构建的，即便业务代码未调用它们，整个 `libavcodec` 仍受 GPL 约束。因此必须通过**三层防线**彻底隔离：

### 1. 第一层：独立 LGPL FFmpeg 构建脚本（依赖层隔离）
商业发版**不使用** Homebrew / apt / vcpkg 默认的 GPL FFmpeg，而是由专用构建脚本产出干净的 LGPL 动态库并随安装包分发（满足 LGPL 动态链接可替换要求）：

```bash
./configure \
  --disable-gpl --disable-nonfree \
  --enable-shared --disable-static \
  --disable-programs --disable-doc --disable-swscale \
  --enable-libdav1d --enable-libvpx --enable-libopus \
  --enable-libsvtav1 --enable-libopenh264 \
  # 以下硬件编码器均属 LGPL / 运行时动态加载系统驱动，不触发 GPL：
  --enable-nvenc --enable-amf --enable-libvpl --enable-mediafoundation \ # Windows
  --enable-vaapi --enable-v4l2-m2m \                                    # Linux
  --enable-videotoolbox --enable-audiotoolbox                           # macOS
```

- **开源/本地开发**：可用系统或 Homebrew FFmpeg，配置 `-DYACUT_ALLOW_GPL_CODECS=ON`。
- **商业闭源构建**：CMake 指定自建 LGPL FFmpeg 路径（`-DFFMPEG_ROOT=...`），配置 `-DYACUT_ALLOW_GPL_CODECS=OFF`。

### 2. 第二层：CMake 与代码编译期隔离
- `YACUT_ALLOW_GPL_CODECS=OFF` 时，编译期直接屏蔽所有 `libx264` / `libx265` 探测逻辑与专用参数分支。

### 3. 第三层：CI / 打包期自动化合规门禁
在商业发布流水线末尾执行强制检查，任一项不通过即阻断发布：
1. **二进制依赖扫描**：
   - Windows（`dumpbin /dependents` / `objdump -p`）、macOS（`otool -L`）、Linux（`ldd`）检查打包目录及动态库依赖链，确认**完全不存在** `libx264`、`libx265`、`libswscale`、`libfdk-aac`。
2. **运行时 FFmpeg 配置自检（单元测试门禁）**：
   - 在 `!YACUT_ALLOW_GPL_CODECS` 构建下检查 `avcodec_configuration()` 不包含 `--enable-gpl` / `--enable-nonfree` / `--enable-libx264` / `--enable-libx265`；
   - 断言 `avcodec_find_encoder_by_name("libx264") == nullptr` 且 `avcodec_find_encoder_by_name("libx265") == nullptr`。
