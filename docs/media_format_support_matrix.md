# YACut.CLI 全平台音视频、容器与像素格式支持及许可汇总表（临时双许可口径）

> **说明**：本表基于当前仓库源码实现（含音频编解码底座、通用 8/10-bit 视频解码、Windows D3D11VA / Apple VideoToolbox / Linux NVDEC·VA-API·V4L2 M2M 硬件探测、Apple VideoToolbox 与 Win/Linux/V4L2 M2M 硬件视频编码、许可分流软编 `SVT-AV1`/`OpenH264`、**带 Alpha 透明视频导出** `ProRes 4444/XQ · WebM VP9 Alpha · macOS HEVC Alpha`、MP3 编码、全量 8/10-bit 像素格式与 12/16-bit 归一化、**SVG / Lottie（ThorVG v1.0.0）矢量解码**，以及 **PQ/HLG + BT.2390 HDR 闭环与 ACES 2.0 + Bradford CAT + 桌面端 OpenColorIO v2 / `.cube` 3D LUT 色彩管线**）汇总分类。
> - **许可评估口径（临时）**：当前开发阶段暂采用 **AGPLv3 + 商业闭源双许可**（见 [`LICENSE-COMMERCIAL.md`](../LICENSE-COMMERCIAL.md) 与 [`src/yacut/ffmpeg/CMakeLists.txt`](../src/yacut/ffmpeg/CMakeLists.txt)），主要出于**编解码器代码许可证边界（`libx264`/`libx265` GPL v2 隔离、FFmpeg LGPL 动态链接与禁止 `libswscale`）及音视频标准专利池（H.264 / HEVC / AAC / AC-3 等商业专利合规，优先走 OS 硬件/原生编解码并配合免专利软库 `libdav1d`/`SVT-AV1`/`libvpx`/`OpenH264`）**的综合考虑；商业闭源发行须使用 `-DYACUT_ALLOW_GPL_CODECS=OFF`，后续随项目成熟可能调整。
> - **状态图例**：`✅ 硬` = 平台原生/硬件加速（已实现探测与自动回落）；`✅ 软` = 通用软件实现/兜底；`✅ 原生` = OS 原生库（零第三方依赖）；`🟡 观察/部分` = 观察性支持或受限于条件；`⏳ 待补` = 已预留契约但未落地；`❌ 不支持` = 明确拒绝或不在边界内。
> - **验证说明**：
>   - **macOS arm64 实机验证**：Apple 全栈（VideoToolbox 8/10-bit H.264/HEVC/ProRes 硬解与硬编、**Metal → IOSurface CVPixelBuffer → VideoToolbox 零拷贝导出**、**Metal EDR `RGBA16Float` 线性直通上屏**、AudioToolbox 编解码、Metal 10-bit 零拷贝 + `WorkingColorSpace::bt2020_hdr` 线性直通与 `P010` 回读、CoreAudio）+ `Muxer` `mdcv`/`clli` 写回 + **WebP 图片编码**（`libwebp` + 内置 RFC 9649 `VP8L`）+ 无头 ICC v2/v4 / 10-bit 图片 / APNG / Animated WebP + FFmpeg 许可分流软编（SVT-AV1 / OpenH264 / `libvpx-vp9` / `prores_ks`）+ WebM/MOV/MP4/MKV/MP3 导出已在真实 macOS arm64 宿主通过全量单测（**623/623**）与压测（**35/35**）；
>   - **Windows 实机验证**：Windows + RTX 3060 Ti 宿主已通过最新全量单测（**642/642**）与引擎压测（**35/35**，`-Werror` 零告警），涵盖 D3D11VA 8/10-bit + D3D11VA→Vulkan 外部显存零拷贝、MF Audio、Vulkan 硬件 3D LUT IDT/ODT（ACES 2.0 / OpenColorIO v2.5.2）、Lottie（ThorVG v1.0.0）、ProRes 4444/XQ 与 WebM VP9 Alpha 透明视频导出往返、WIC 与 WASAPI；HDR10/scRGB 物理 HDR 监视器点亮待接入真实 HDR 显示器回归；
>   - **Linux 验证**：已落地 `FFmpegLinuxHwVideoDecoder`（NVDEC/VA-API 含 DMA-BUF→Vulkan 零拷贝/V4L2 M2M）、`FFmpegHwVideoEncoder`（NVENC/VA-API/V4L2 M2M，含 VP9 VA-API/QSV）、`LinuxAlsaAudioOutput`（`libasound.so.2` 动态加载，透明兼容 PipeWire/PulseAudio/嵌入式 ALSA）与无声卡静音自动降级，待 Linux 宿主实机回归；iOS / Android / 鸿蒙为架构设计与规划态对照。视频硬编与许可分流详案见 [`video_encoding_plan.md`](video_encoding_plan.md)。

---

## 一、视频解码（Video Decode）

| 视频编码 | Windows | macOS | Linux（无头/桌面/嵌入式） | iOS | Android | 鸿蒙 NEXT | 实际实现路径与回落顺序 | 许可与专利合规状态（临时双许可） |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **H.264 / AVC (8-bit)** | ✅ 硬 + 软 | ✅ 硬 + 软 | ✅ 硬(探测) + 软 | ⏳ 硬（VT 共享源码） | ⏳ 硬（AMediaCodec） | ⏳ 硬（AVCodec Kit） | Win: D3D11VA → FFmpeg 软解<br>Mac: VideoToolbox(零拷贝 Metal) → FFmpeg<br>Linux: [`linux_hw_video_decoder.cpp`](../src/yacut/ffmpeg/linux_hw_video_decoder.cpp)（NVDEC → VA-API → V4L2 M2M）→ FFmpeg | 硬解由 OS/设备承担专利；软解兜底为动态链接 **LGPL v2.1+** FFmpeg |
| **H.265 / HEVC (8-bit / 10-bit Main10，含 HDR10 / HLG / DV 8.x)** | ✅ 硬(8/10) + 软 | ✅ 硬(8/10) + 软 | ✅ 硬(8/10 探测) + 软 | ⏳ 硬（VT 共享源码） | ⏳ 硬（AMediaCodec） | ⏳ 硬（AVCodec Kit） | Win: D3D11VA（`HEVC_VLD_MAIN`/`MAIN10` 输出 `NV12`/`P010`）→ FFmpeg<br>Mac: VideoToolbox（`420v`/`x420` 零拷贝 Metal）→ FFmpeg<br>Linux: NVDEC → VA-API → V4L2 M2M（输出 `NV12`/`P010`）→ FFmpeg | 硬解优先规避复杂专利池；软解兜底动态链接 **LGPL v2.1+** |
| **AV1 (8-bit / 10-bit)** | ✅ 硬(8/10) + 软 | ✅ 硬(M3+) + 软 | ✅ 硬(8/10 探测) + 软 `libdav1d` | ⏳ 硬(A17 Pro+) + 软 | ⏳ 硬(Android 14+) + 软 | ⏳ 软为主 | Win: D3D11VA(`AV1_VLD_PROFILE0` 输出 `NV12`/`P010`) → `libdav1d`<br>Mac: VT(`VTIsHardwareDecodeSupported`) → `libdav1d`<br>Linux: NVDEC → VA-API → `libdav1d` | **`libdav1d` BSD-2-Clause + 免专利费**，商业闭源静态/动态均零障碍 |
| **VP9 (8-bit / 10-bit Profile 2，无 Alpha)** | ✅ 硬(8/10) + 软 | ✅ 硬(macOS 11+) + 软 | ✅ 硬(8/10 探测) + 软 | ⏳ 软为主 | ⏳ 硬（CDD 强制） | ⏳ 软为主 | Win: D3D11VA（`PROFILE0`/`10BIT_PROFILE2` 输出 `NV12`/`P010`）→ FFmpeg `vp9`/`libvpx-vp9`<br>Mac: VT(支持机型) → FFmpeg<br>Linux: NVDEC → VA-API → V4L2 M2M → FFmpeg | **BSD-3 (`libvpx`) / LGPL v2.1+**，**免专利费** |
| **VP9 Alpha / VP8 Alpha (WebM)** | ✅ 软（含 Alpha 主动走软） | ✅ 软（含 Alpha 主动走软） | ✅ 软（含 Alpha 主动走软） | ⏳ 软 | ⏳ 软 | ⏳ 软 | 检测到 `alpha_mode=1` 自动跳过硬解，透传 `AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL` 走 **`libvpx-vp9` / `libvpx`** 输出 `YUVA420P` | **`libvpx` BSD-3-Clause + 免专利费** |
| **VP8 (8-bit)** | ✅ 硬(视 GPU) + 软 | ✅ 软（无硬件硅片） | ✅ 硬(探测) + 软 | ⏳ 软 | ⏳ 硬（CDD 强制） | ⏳ 软 | Win: D3D11VA(若 GPU Profile 支持) → FFmpeg `vp8`/`libvpx`<br>Linux: NVDEC → VA-API → V4L2 M2M → FFmpeg | **BSD-3 / LGPL v2.1+，免专利费** |
| **Apple ProRes（422 / 422 HQ / LT / Proxy，10-bit）** | ✅ 软（无硬件硅片） | ✅ 硬(M1 Pro+) + 软 | ✅ 软（无硬件硅片） | ⏳ 硬(Pro 机型) + 软 | ⏳ 软 | ⏳ 软 | Mac: VideoToolbox（`apch`/`apcn`/`apcs`/`apco` 输出 `P010`）→ FFmpeg `prores`<br>Win/Linux: FFmpeg `prores` 输出 `YUV422P10LE` 进 GPU `R16_UNORM` Shader | OS 原生 / 动态链接 **LGPL v2.1+**（开源解码无商标限制） |
| **Apple ProRes 4444 / 4444 XQ（含 10-bit Alpha）** | ✅ 软（无硬件硅片） | ✅ 软（含 Alpha 主动走软） | ✅ 软（无硬件硅片） | ⏳ 软 | ⏳ 软 | ⏳ 软 | 带 Alpha 自动跳过硬解，走 FFmpeg `prores` 输出 `YUVA444P10LE` 直通 4-plane `R16_UNORM` Shader（保完整 10-bit Alpha 与预乘） | 动态链接 **LGPL v2.1+** |
| **MJPEG** | ✅ 硬(探测) + 软 | ✅ 硬(探测) + 软 | ✅ 硬(探测) + 软 | ⏳ 硬/软 | ⏳ 软 | ⏳ 软 | Win: D3D11VA(`MJPEG_VLD_420` 探测) → FFmpeg `mjpeg`<br>Linux: NVDEC → VA-API → V4L2 M2M → FFmpeg（自动保留 `YUVJ*` Full-Range） | **LGPL v2.1+**，专利已过期，商业友好 |
| **MPEG-4 Part 2 (`mp4v`/Xvid/DivX)** | ✅ 硬(探测) + 软 | ✅ 硬(探测) + 软 | ✅ 硬(探测) + 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | Win: D3D11VA(`MPEG4PT2_VLD` 探测) → FFmpeg `mpeg4`<br>Linux: NVDEC → VA-API → V4L2 M2M → FFmpeg（`raw_packet` + `extradata` 直通） | **LGPL v2.1+**，主要专利已过期 |
| **MPEG-2 / MPEG-1** | ✅ 硬(MPEG-2) + 软 | ✅ 硬(探测) + 软 | ✅ 硬(MPEG-2 探测) + 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | Win: D3D11VA(MPEG-2) → FFmpeg `mpeg2video`/`mpeg1video`<br>Linux: NVDEC → VA-API → V4L2 M2M → FFmpeg | **LGPL v2.1+**，专利已过期 |
| **WMV1 / WMV2 / WMV3 / VC-1** | ✅ 硬(WMV3/VC-1) + 软 | ✅ 软（无硬件硅片） | ✅ 硬(WMV3/VC-1 探测) + 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | Win: D3D11VA(VC-1/WMV3) → FFmpeg<br>Linux: NVDEC → VA-API → V4L2 M2M(VC-1) → FFmpeg `wmv1`/`wmv2`/`wmv3`/`vc1` | **LGPL v2.1+**（专利基本过期） |
| **动图 GIF / APNG / Animated WebP（多帧视频流）** | ✅ 软（无硬件硅片） | ✅ 软（无硬件硅片） | ✅ 软（无硬件硅片） | ⏳ 软 | ⏳ 软 | ⏳ 软 | GIF & APNG 走 FFmpeg `gif`/`apng` 多帧解码；Animated WebP 经自研纯 C++ RIFF `ANIM`/`ANMF` 合成器 [`animated_webp.cpp`](../src/yacut/ffmpeg/animated_webp.cpp) 驱动 `AV_CODEC_ID_WEBP` 输出 `RGBA8` 并支持精确 Seek | **LGPL v2.1+** + 自有零依赖 RIFF 解析器 |
| **Lottie 矢量动画（`.json`）** | ✅ 软（ThorVG） | ✅ 软（ThorVG） | ✅ 软（ThorVG） | ✅ 软（源码共享） | ✅ 软（源码共享） | ✅ 软（源码共享） | 内置源码引入 **ThorVG v1.0.0**（`third_party/thorvg`），经 [`lottie_decoder.cpp`](../src/yacut/pipeline/lottie_decoder.cpp) 贯通 `probe_media` / `IImageDecoder` / `RealClipDecodeSession`，按目标分辨率动态光栅化为带 Alpha `BGRA8` | **MIT**（ThorVG v1.0.0，免专利、商业闭源静态链接零障碍） |
| **H.266 / VVC (8/10-bit)** | 🟡 观察性软解 | 🟡 观察性软解 | 🟡 观察性软解 | ⏳ 软 | ⏳ 软 | ⏳ 软 | FFmpeg 7+ 原生 `vvc` 软解（含 10-bit，不投入硬解与编码） | **LGPL v2.1+**；⚠️ 专利池早期复杂，仅作观察性兼容 |
| **Rawvideo（无压缩 AVI/NUT）** | ✅ 软（纯内存拷贝） | ✅ 软（纯内存拷贝） | ✅ 软（纯内存拷贝） | ⏳ 软 | ⏳ 软 | ⏳ 软 | `MediaStreamReader` 透传 `codec_tag`/`pixel_format` 至 FFmpeg `rawvideo`（含 `P210`/`P410`/`P016` 等） | **LGPL v2.1+**，无专利 |
| **Dolby Vision Profile 8.4 / 8.1** | ✅ 硬 + 软（基底层） | ✅ 硬 + 软（基底层） | ✅ 硬(10-bit 探测) + 软（基底层） | ⏳ 硬（基底层） | ⏳ 硬（基底层） | ⏳ 硬（基底层） | 无缝解码 10-bit HLG (8.4) / HDR10 PQ (8.1) 兼容基底层并经 BT.2390 映射至 SDR/线性 BT.709 | 兼容基底层遵循标准 HEVC/HLG/PQ，无需 Dolby 私有 SDK |
| **Dolby Vision Profile 5** | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | `MediaStreamReader` 解析 `AV_PKT_DATA_DOVI_CONF` 并在 `RealClipDecodeSession` 显式拒绝，避免紫绿花屏 | 专有 IPTPQc2 空间，需 Dolby 授权（不在支持边界内） |

---

## 二、视频编码（Video Encode，硬编优先 + `YACUT_ALLOW_GPL_CODECS` 许可分流，详见 [`video_encoding_plan.md`](video_encoding_plan.md)）

| 视频编码 | Windows | macOS | Linux（桌面 / 嵌入式） | 移动端（iOS/Android/OHOS） | 实际实现与回落路径 | 许可与专利合规状态（临时双许可） |
| --- | --- | --- | --- | --- | --- | --- |
| **H.264 (8-bit)** | ✅ 硬(NVENC/QSV/AMF/MF) + 软 | ✅ 硬(VideoToolbox) + 软 | ✅ 硬(NVENC/VA-API/**V4L2 M2M**) + 软 | ⏳ 硬（VT 共享 / AMediaCodec / AVCodec） | Win/Linux: [`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)<br>Mac: [`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp)<br>软编兜底: [`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp)（开源 `libx264`→`libopenh264` / 商业仅 `libopenh264`） | 商业闭源设 `-DYACUT_ALLOW_GPL_CODECS=OFF`，硬编优先、无 GPU 兜底走 **`OpenH264`**（BSD-2），编译期屏蔽 GPL `libx264` |
| **H.265 / HEVC (8-bit / 10-bit Main10)** | ✅ 硬(8/10: NVENC/QSV/AMF/MF) + 软(仅开源 8-bit) | ✅ 硬(8/10: VideoToolbox) + 软(仅开源 8-bit) | ✅ 硬(8/10: NVENC/VA-API/**V4L2 M2M**) + 软(仅开源 8-bit) | ⏳ 硬（VT 共享 / AMediaCodec / AVCodec） | 同上；商业闭源（`YACUT_ALLOW_GPL_CODECS=OFF`）无硬编时显式返回 `unsupported_format`，严禁回落 GPL `libx265` | 商业闭源严禁链接 `libx265`（GPL v2），无硬编引导切换 AV1 / H.264 |
| **AV1 (8-bit / 10-bit)** | ✅ 硬(NVENC/QSV/AMF/MF) + 软 `SVT-AV1` | ✅ 硬(M3+ 探测) + 软 `SVT-AV1` | ✅ 硬(NVENC/VA-API) + 软 `SVT-AV1` | ⏳ 硬（A17 Pro+ / Android 14+）→ `SVT-AV1` | 硬编优先 → **`libsvtav1`**（回退 `libaom-av1`），已打通 MP4 (`av01`) / MKV (`V_AV1`) 封装往返 | **`SVT-AV1`（BSD-3 Clear + 免专利费）**，商业闭源无 GPU 主力软编 |
| **VP9 (8-bit / 10-bit)** | ✅ 硬(QSV 探测) + 软 `libvpx-vp9` | ✅ 软 `libvpx-vp9`（无硬件硅片） | ✅ 硬(VA-API/QSV 探测) + 软 `libvpx-vp9` | ⏳ 硬(部分) → `libvpx-vp9` | Win/Linux: [`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)（`vp9_qsv` / `vp9_vaapi`）→ `libvpx-vp9`；已打通 WebM（VP9 + Opus）导出 | **`libvpx-vp9`（BSD-3 + 免专利费）**，开源与商业闭源均可用 |
| **Apple ProRes（422 / 422 HQ / LT / Proxy，10-bit）** | ✅ 软 `prores_ks`（无硬件硅片） | ✅ 硬(VideoToolbox) + 软 | ✅ 软 `prores_ks`（无硬件硅片） | ⏳ 硬(Pro 机型 VT) + 软 | Mac: [`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp)（`apco`/`apcs`/`apcn`/`apch` P210 10-bit）；Win/Linux: `prores_ks`（`YUV422P10LE`）→ MOV | OS 原生 / 动态链接 **LGPL v2.1+**（非认证软编不打 Apple 商标） |
| **Apple ProRes 4444 / 4444 XQ（10-bit 带 Alpha 透明导出）** | ✅ 软 `prores_ks`（`YUVA444P10LE`） | ✅ 硬(VideoToolbox `ap4h`/`ap4x`) + 软 | ✅ 软 `prores_ks`（`YUVA444P10LE`） | ⏳ 硬(Pro 机型 VT) + 软 | `preserve_alpha=true` + Straight Alpha 反预乘；Mac VT 原生 `ap4h`/`ap4x`（`32BGRA`）→ 跨平台 `prores_ks`（`YUVA444P10LE`、`alpha_bits=16`）→ MOV | OS 原生 / 动态链接 **LGPL v2.1+** |
| **WebM / MKV VP9 Alpha（带 Alpha 透明导出）** | ✅ 软（双路 `libvpx-vp9`） | ✅ 软（双路 `libvpx-vp9`） | ✅ 软（双路 `libvpx-vp9`） | ⏳ 软 | `preserve_alpha=true` 走双路同步 `libvpx-vp9`（主色 `YUV420P` + 全范围灰度 Alpha），写入 `alpha_mode=1` 与 8B BE `BlockAddID=1`（`AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL`）→ WebM / MKV | **`libvpx-vp9`（BSD-3 + 免专利费）**，开源与商业闭源均可用 |
| **HEVC with Alpha（`.mov` 透明导出）** | ❌（无系统编码器） | ✅ 硬(VideoToolbox `'muxa'`) | ❌（无系统编码器） | ⏳ 硬（VT 共享源码） | macOS [`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp) 使用 `kCMVideoCodecType_HEVCWithAlpha` (`'muxa'`) + `kCVPixelFormatType_32BGRA` 直出 MOV | Apple 系统 API（OS 承担专利授权） |
| **H.266 / VVC 编码** | ❌ 不支持 | ❌ 不支持 | ❌ 不支持 | ❌ 不支持 | 明确排除 | 编码极慢 + 专利复杂，不在支持边界 |

---

## 三、音频编解码与输出（Audio Decode / Encode / Output）

### 3.1 音频解码

| 音频编码 | Windows | macOS | Linux | iOS | Android | 鸿蒙 NEXT | 实际实现与回落顺序 | 许可与专利合规状态（临时双许可） |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **AAC (LC / HE / HEv2)** | ✅ 原生(MF) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生(AT 共享) | ⏳ 原生(MediaCodec) | ⏳ 原生(AVCodec) | Win: `mf_audio_decoder` → FFmpeg<br>Mac: `audiotoolbox_audio_decoder` → FFmpeg | 优先 OS 原生规避专利风险；软解兜底动态链接 **LGPL v2.1+**（禁 `libfdk-aac`） |
| **MP3** | ✅ 原生(MF) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生(AT) | ⏳ 原生 | ⏳ 原生 | 同上 | 专利已于 2017 年过期；OS 原生 + **LGPL v2.1+**（无 FFmpeg 可选 `minimp3` CC0） |
| **PCM / WAV (`u8`/`s16`/`s24`/`s32`/`f32`/`alaw`/`ulaw`)** | ✅ 原生直通 + 软 | ✅ 原生直通 + 软 | ✅ 软 | ⏳ 原生直通 | ⏳ 软/原生 | ⏳ 软/原生 | Win MF / Apple AT 零开销直通 PCM，复杂变体回落 FFmpeg | **免专利**，自有代码 + **LGPL v2.1+** |
| **FLAC** | ✅ 原生(MF) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生(AT) | ⏳ 原生 | ⏳ 原生 | Win MF / Apple AT 优先 → FFmpeg | **免专利**；OS 原生 / **LGPL v2.1+** / `dr_flac`(MIT-0) |
| **ALAC** | ✅ 原生(MF) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生(AT) | ⏳ 软 | ⏳ 软 | Win MF / Apple AT 优先 → FFmpeg | **免专利**（Apple Apache-2.0 开源）/ **LGPL v2.1+** |
| **Opus** | ✅ 原生(若已装扩展) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生(AT) | ⏳ 原生 | ⏳ 原生 | Win MF 动态 `MFTEnumEx` 探测 → FFmpeg；Mac AT → FFmpeg | **免专利**；OS 原生 / **BSD-3 (`libopus`)** / **LGPL v2.1+** |
| **Vorbis (OGG)** | ✅ 软 | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 原生 + 软 | ⏳ 原生 + 软 | 动态链接 LGPL FFmpeg 软解（无 FFmpeg 可用 `stb_vorbis` MIT） | **免专利**，商业友好 |
| **AC-3 / E-AC-3 (Dolby Digital / Plus)** | ✅ 原生(视 SKU) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生(AT) | ⏳ 视机型 + 软 | ⏳ 视机型 + 软 | Win11 24H2 移除内置 AC-3 时自动回落 FFmpeg；Mac AT 原生优先；支持 5.1 布局保留与 BS.775 下混 | ⚠️ 受专利保护；优先 OS 原生，软解兜底动态链接 **LGPL v2.1+**（禁 GPL `liba52`） |
| **DTS / WMA / AMR** | ✅ 软（WMA 优先 MF） | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 软(AMR 原生) | ⏳ 软(AMR 原生) | 通用 FFmpeg 软解（`dca` / `wmav1-2` / `amrnb-wb`） | 动态链接 **LGPL v2.1+**（禁 GPL `libdca`） |
| **Dolby Atmos / DTS:X 对象空间音频** | ❌ 对象不支持（5.1 基底层可读） | ❌ 同左 | ❌ 同左 | ❌ 同左 | ❌ 同左 | ❌ 同左 | 仅解码 E-AC-3 5.1 基底层并保留布局/下混 | 需商业授权与专有对象渲染器，不在支持边界 |

### 3.2 音频编码与播放输出

| 能力 | Windows | macOS | Linux | iOS / Android / OHOS | 实现路径与声道布局支持 | 许可状态 |
| --- | --- | --- | --- | --- | --- | --- |
| **AAC-LC 编码** | ✅ 原生(MF) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生 | `mf_audio_encoder` / `audiotoolbox_audio_encoder`（含 ASC 提取）→ FFmpeg 原生 `aac` | OS 原生零第三方依赖；软编兜底 **LGPL v2.1+** |
| **FLAC 编码** | ✅ 原生(MF) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生/软 | Win MF FLAC / Apple AT FLAC → FFmpeg `flac` | **免专利**，OS 原生 + **LGPL v2.1+** |
| **Opus 编码** | ✅ 原生(MF 探测) + 软 (`libopus`) | ✅ 原生(AT) + 软 | ✅ 软 (`libopus`) | ⏳ 原生/软 | Win: `mf_audio_encoder`（`MFTEnumEx` 探测 Win10+ Opus MFT）→ FFmpeg `libopus`<br>Mac: Apple AT Opus → FFmpeg `libopus` | **免专利**，**BSD-3 (`libopus`)** + **LGPL v2.1+** |
| **ALAC 编码** | ✅ 原生(MF 探测) + 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生/软 | Win: `mf_audio_encoder`（`MFTEnumEx` 探测 Win10+ ALAC MFT）→ FFmpeg `alac`<br>Mac: Apple AT ALAC → FFmpeg `alac` | **免专利**，OS 原生 + **LGPL v2.1+** |
| **PCM (`s16le`/`f32le`) 封装与 WAV** | ✅ 原生 | ✅ 原生 | ✅ 原生 | ⏳ 原生 | MOV/MP4/MKV 内封 PCM + 44B RIFF(1-2ch) / 68B `WAVEFORMATEXTENSIBLE`(>2ch 含 `dwChannelMask`) | **免专利**，自有代码 |
| **MP3 编码** | ✅ 软 (`libmp3lame`) | ✅ 软 (`libmp3lame`) | ✅ 软 (`libmp3lame`) | ⏳ 软 (`libmp3lame`) | `AudioExportCodec::mp3` → FFmpeg `libmp3lame`（支持 `.mp3` 纯音频与 `.mkv`/`.mp4` 封装） | `libmp3lame` 为 **LGPL v2**（随 LGPL FFmpeg 动态链接，专利已过期，开源/商业均可用） |
| **声道布局与下混** | ✅ 全链路 | ✅ 全链路 | ✅ 全链路 | ⏳ 共享核心 | `core::ChannelLayout` 全链路透传 + `SampleConverter` 归一化 ITU-R BS.775 下混 + `AudioMixer` C1 Soft Limiter | 自有代码 + 动态链接 **LGPL `libswresample`** |
| **实时播放输出 (Sink)** | ✅ WASAPI（含多声道掩码） | ✅ CoreAudio AudioQueue（含布局） | ✅ ALSA / PipeWire（`libasound` 动态加载） | ⏳ AudioUnit / AAudio / OHAudio | 原生低延迟硬件回调（Linux 通过 [`alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp) 透明兼容 PipeWire/PulseAudio/嵌入式 ALSA） | 系统 API / 动态加载 **LGPL v2.1+** `libasound` |

---

## 四、容器格式（Container Demux / Probe / Mux）

| 容器格式 | Demux（解封装） | Probe（探测） | Mux（封装导出） | 关键特性支持 | 许可状态 |
| --- | --- | --- | --- | --- | --- |
| **MP4 / MOV / M4A / 3GP** | ✅ 支持 | ✅ 支持 | ✅ 支持（含 `+faststart` + `mdcv`/`clli` + 透明 Alpha） | Edit List `DISCARD`、Display Matrix/SAR、`stss` 关键帧索引、流级 HDR/DV Side Data 读写（`mdcv`/`clli`）、ProRes 4444/XQ（`ap4h`/`ap4x`）与 HEVC Alpha（`'muxa'`）、多音频编码封装 | 动态链接 **LGPL v2.1+** (`libavformat`) |
| **MKV (Matroska)** | ✅ 支持 | ✅ 支持 | ✅ 支持（`.mkv`→`matroska` 含 VP9 Alpha） | 非 NALU 包直通、多音轨选择、字幕流（SRT/ASS/VTT）Demux、流级 HDR Side Data、VP9 Alpha (`alpha_mode=1` + `BlockAdditional`) 读写 | 动态链接 **LGPL v2.1+** |
| **WebM** | ✅ 支持 | ✅ 支持 | ✅ 支持（VP9/VP9 Alpha / AV1 + Opus） | VP9 / VP8 / AV1 + Opus / Vorbis + **WebM Alpha (`alpha_mode=1` + `BlockAdditional`)** 双向解码与导出 | 动态链接 **LGPL v2.1+** |
| **MPEG-TS / FLV / AVI / ASF(WMV) / NUT** | ✅ 支持 | ✅ 支持 | ❌ 非目标 | 非 NALU 包直通、33-bit 时间戳回绕展开、`rawvideo` 像素格式与 `codec_tag` 透传 | 动态链接 **LGPL v2.1+** |
| **纯音频容器（WAV / FLAC / OGG / MP3 / AIFF）** | ✅ 支持 | ✅ 支持 | ✅ WAV（44B/68B）+ MP3 + M4A + OGG | 跳过 `attached_pic` 专辑封面、精确声道布局保留（WAV >4GB RF64 待后续补齐） | 动态链接 **LGPL v2.1+** + 自有 WAV 写出 |
| **动图 GIF** | ✅ 支持（按视频流） | ✅ 支持 | ❌ 非目标 | 多帧动图读取直接走视频管线解出 `BGRA8`/`RGBA8`；导出明确排除在边界之外 | 动态链接 **LGPL v2.1+** |
| **广电专用容器（MXF / HLS / DASH）** | ❌ 不在目标 | ❌ 不在目标 | ❌ 不支持 | 明确排除在核心边界之外 | — |

> **语言标签归一化**：容器流元数据中的语言标签由 [`ffmpeg_common.hpp`](../src/yacut/ffmpeg/ffmpeg_common.hpp) 中的 `normalize_language_tag()` 统一将 ISO 639-2/B 规范化为 ISO 639-2/T（如 `chi → zho`、`fre → fra`、`ger → deu`），确保多音轨/字幕探测输出一致。

---

## 五、像素格式（Pixel Formats）与色彩/GPU Shader 支持

> **架构约定（严格遵守禁 `libswscale` 约束）**：核心渲染与管线收敛在 **16 种原生格式（9 种 8-bit + 7 种 10-bit）**，全部由 Vulkan / Metal GPU 着色器与 CPU 兜底直接支持（借助 `sample_scale` 复用同一套 2/3/4-plane Shader，无需额外 Shader 文件）；其余边缘 8-bit 与 12/16-bit 格式在 `FFmpegSoftVideoDecoder` 输出边界纯 C++ 归一化，零 `libswscale` 依赖。

| 分类 | 像素格式 | Windows (Vulkan GPU) | macOS (Metal GPU) | 跨平台 CPU 兜底 | 着色器 / 处理路径 | 色彩范围、HDR 与 Alpha 支持 |
| --- | --- | --- | --- | --- | --- | --- |
| **核心 8-bit YUV（2 平面）** | `NV12` | ✅ GPU 直通 | ✅ GPU 直通（+ `CVPixelBuffer` 零拷贝） | ✅ AVX2 / NEON / Scalar | 2-plane `color_convert_nv12` / `mf_convert_nv12` | Limited / Full；BT.601 / 709 / 2020 NCL + 线性 `RGBA16F` |
| **核心 10-bit YUV（2 平面 MSB）** | `P010`（D3D11VA / VideoToolbox `x420`/`xf20`） | ✅ GPU 直通（`R16_UNORM` + `R16G16_UNORM`） | ✅ GPU 直通（`R16Unorm` + `RG16Unorm`，**+ `CVPixelBuffer` 零拷贝**） | ✅ 10-bit 浮点直出 | 复用 2-plane Shader（`sample_scale = 65535/65472`） | Limited / Full；**PQ / HLG EOTF + BT.2390 HDR→SDR + BT.2020→BT.709** |
| **核心 8-bit YUV（3 平面）** | `YUV420P` / `YUV422P` / `YUV444P` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ SIMD(420) / Scalar(422/444) | **复用同一套 3-plane 归一化 UV 着色器**（`color_convert_yuv420p` / `mf_convert_yuv420p`） | Limited / Full；全色域矩阵 + 线性 `RGBA16F` |
| **核心 10-bit YUV（3 平面 LSB）** | `YUV420P10LE` / `YUV422P10LE` / `YUV444P10LE`（HEVC/AV1/VP9/ProRes 422） | ✅ GPU 直通（`R16_UNORM` × 3） | ✅ GPU 直通（`R16Unorm` × 3） | ✅ 10-bit 浮点直出 | 复用 3-plane Shader（`sample_scale = 65535/1023`） | Limited / Full；**PQ / HLG + BT.2390 HDR→SDR + BT.2020→BT.709** |
| **Full-Range JPEG YUV** | `YUVJ420P` / `YUVJ422P` / `YUVJ444P` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ 支持 | 映射至 `yuv420p`/`422p`/`444p` + `ColorRange::full`，直接复用 3-plane 着色器 | 自动标记 **Full-Range**，零额外拷贝 |
| **核心 8-bit YUVA（4 平面透明视频）** | `YUVA420P` / `YUVA422P` / `YUVA444P` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ Scalar（含预乘） | 4-plane 着色器（[`color_convert_yuva.frag`](../src/yacut/platform/vulkan/shaders/color_convert_yuva.frag) / `mf_convert_yuva`） | Straight Alpha 输入 → 线性工作空间 Premultiplied Alpha 输出 |
| **核心 10-bit YUVA（4 平面透明视频）** | `YUVA420P10LE` / `YUVA422P10LE` / `YUVA444P10LE`（ProRes 4444 Alpha 等） | ✅ GPU 直通（`R16_UNORM` × 4） | ✅ GPU 直通（`R16Unorm` × 4） | ✅ 10-bit 浮点直出（含预乘） | 复用 4-plane Shader（`sample_scale = 65535/1023`） | 10-bit Straight Alpha → Premultiplied Alpha + **PQ/HLG BT.2390** |
| **核心 8-bit RGB** | `RGBA8` / `BGRA8` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ 支持 | 1-plane `color_convert_rgb` / `mf_convert_rgb` | Full-Range + Straight/Premult Alpha（图片解码统一标注 `TransferFunction::srgb`） |
| **边缘 8-bit YUV（无损归一化）** | `NV21`、`YUYV422`、`UYVY422`、`YUV440P`/`YUVJ440P`、`YUV410P`、`YUV411P`/`YUVJ411P` | ✅ 经归一化进 GPU | ✅ 经归一化进 GPU | ✅ 经归一化进 CPU | 在 `soft_video_decoder` 输出边界纯 C++ 拆包/换序为 `nv12`/`yuv422p`/`yuv444p`/`yuv420p`（零 `libswscale`） | 保留原 `ColorRange` 与矩阵信息 |
| **边缘 8-bit RGB / 灰度 / 调色板（无损归一化）** | `RGB24`/`BGR24`、`RGB0`/`BGR0`、`ARGB`/`ABGR`/`0RGB`/`0BGR`、`GBRP`/`GBRAP`、`GRAY8`/`YA8`、`PAL8` | ✅ 经归一化进 GPU | ✅ 经归一化进 GPU | ✅ 经归一化进 CPU | 在 `soft_video_decoder` 输出边界纯 C++ 归一化为 `rgba8` / `bgra8`（零 `libswscale`） | 自动设置 `MatrixCoefficients::identity`、`ColorRange::full` 及对应 Alpha 标志 |
| **高位深边缘格式（12/16-bit / 半平面高精度归一化）** | `YUV420P12LE`/`422P12LE`/`444P12LE`、`YUVA422P12LE`/`444P12LE`、`YUV*16LE`/`YUVA*16LE`、`YUV*10BE`、`P210LE`/`P410LE`/`P016LE`、`GRAY10/12/16LE` | ✅ 经归一化进 10-bit GPU | ✅ 经归一化进 10-bit GPU | ✅ 经归一化进 10-bit CPU | 在 `soft_video_decoder` 输出边界纯 C++ 舍入/拆包/字节序转换为 10-bit 核心格式（零 `libswscale`） | 保留 HDR 传递函数与色域元数据，无 8-bit 截断损失 |
| **内部渲染工作空间、ACES 2.0 / OCIO、HDR 上屏与导出回读** | `RGBA16F`（`BT.709` / `Display P3` / `BT.2020 HDR` / **`ACEScg` AP1 线性**） / `BGRA8` | ✅ Vulkan 桌面默认 `RGBA16F` + **3D LUT (`sampler3D`) IDT/ODT** + **HDR10/scRGB SwapChain 直通** + `NV12`/`P010`/`BGRA8` Straight Alpha 回读 | ✅ Metal 桌面默认 `RGBA16F` + **3D LUT (`texture3d`) IDT/ODT** + **Metal EDR `RGBA16F` 线性直通** + `NV12`/`P010`/`BGRA8` 回读 + **IOSurface 零拷贝直通 VideoToolbox** | ✅ CPU 浮点 + 3D LUT 三线性插值 → `BGRA8` | `EditorConfig::WorkingColorSpace` 支持 SDR / P3 / BT.2020 HDR / **`aces_cg`**（强制 `RGBA16F`）+ 显式 `ColorManagementConfig`（桌面端 **OpenColorIO v2.5 BSD-3** 内置 **ACES 2.0 Studio/CG**、外部 `.ocio`、Look 与 `.cube`，经 **ACEScct Log Shaper + 65³ float 3D LUT** 执行 IDT/ODT；移动端跳过 OCIO 走轻量 Bradford CAT + `.cube`）；静态图抽帧编码同步支持 **PNG / JPEG / WebP（含 Alpha）/ BMP / YUV420P** | 许可：引擎自有代码 + **OpenColorIO v2（BSD-3，桌面可选）** + WebP（`libwebp` BSD-3 + 内置 RFC 9649 `VP8L`） |
