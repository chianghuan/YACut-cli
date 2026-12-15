# YACut.CLI 全平台音视频、容器与像素格式支持及许可汇总表（临时双许可口径）

> **说明**：本表基于当前仓库源码实现（含已落地的音频编解码底座、通用视频解码/Windows D3D11VA/Apple VideoToolbox 能力探测、全量非 10-bit 像素格式与 GPU/CPU 着色器）汇总分类。
> - **许可评估口径（临时）**：当前开发阶段按 **AGPLv3 + 商业闭源双许可**（见 [`LICENSE-COMMERCIAL.md`](../LICENSE-COMMERCIAL.md) 与 [`src/yacut/ffmpeg/CMakeLists.txt`](../src/yacut/ffmpeg/CMakeLists.txt) 仅动态链接 LGPL、禁止 `libswscale` 与 GPL 传染）评估；后续发布策略调整时按需复核。
> - **状态图例**：`✅ 硬` = 平台原生/硬件加速；`✅ 软` = 通用软件实现/兜底；`✅ 原生` = OS 原生库（零第三方依赖）；`🟡 观察/部分` = 观察性支持或受限于条件；`⏳ 待补` = 已预留契约但未落地；`❌ 不支持` = 明确拒绝或不在边界内。
> - **验证说明**：Windows 后端（D3D11VA / MF Audio / Vulkan / WASAPI / FFmpeg）已在真实 Windows + RTX 3060 Ti 宿主通过全量单测与烟测；Apple 后端（VideoToolbox / AudioToolbox / Metal / CoreAudio）已在 Windows 通过严格 Apple SDK Stubs（`-Werror`）静态校验，实机 macOS 硬件执行待 macOS 环境补跑；Linux / iOS / Android / 鸿蒙为架构设计与规划态对照。

---

## 一、视频解码（Video Decode）

| 视频编码 | Windows | macOS | Linux（无头/桌面） | iOS | Android | 鸿蒙 NEXT | 实际实现路径与回落顺序 | 许可与专利合规状态（临时双许可） |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **H.264 / AVC (8-bit)** | ✅ 硬 + 软 | ✅ 硬 + 软 | ✅ 软（VA-API ⏳） | ⏳ 硬（VT 共享源码） | ⏳ 硬（AMediaCodec） | ⏳ 硬（AVCodec Kit） | Win: D3D11VA → FFmpeg 软解<br>Mac: VideoToolbox(零拷贝 Metal) → FFmpeg | 硬解由 OS/设备承担专利；软解兜底为动态链接 **LGPL v2.1+** FFmpeg |
| **H.265 / HEVC (8-bit)** | ✅ 硬 + 软 | ✅ 硬 + 软 | ✅ 软（VA-API ⏳） | ⏳ 硬（VT 共享源码） | ⏳ 硬（AMediaCodec） | ⏳ 硬（AVCodec Kit） | Win: D3D11VA（绕开商店付费扩展）→ FFmpeg<br>Mac: VideoToolbox → FFmpeg | 硬解优先规避复杂专利池；软解兜底动态链接 **LGPL v2.1+** |
| **AV1 (8-bit)** | ✅ 硬 + 软 | ✅ 硬(M3+) + 软 | ✅ 软（`libdav1d`） | ⏳ 硬(A17 Pro+) + 软 | ⏳ 硬(Android 14+) + 软 | ⏳ 软为主 | Win: D3D11VA(`av1`) → `libdav1d`<br>Mac: VT(`VTIsHardwareDecodeSupported`) → `libdav1d` | **`libdav1d` BSD-2-Clause + 免专利费**，商业闭源静态/动态均零障碍 |
| **VP9 (8-bit，无 Alpha)** | ✅ 硬 + 软 | ✅ 硬(macOS 11+) + 软 | ✅ 软 | ⏳ 软为主 | ⏳ 硬（CDD 强制） | ⏳ 软为主 | Win: D3D11VA → FFmpeg `vp9`/`libvpx-vp9`<br>Mac: VT(支持机型) → FFmpeg | **BSD-3 (`libvpx`) / LGPL v2.1+**，**免专利费** |
| **VP9 Alpha / VP8 Alpha (WebM)** | ✅ 软 | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | 检测到 `alpha_mode=1` 自动跳过硬解，透传 `AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL` 走 **`libvpx-vp9` / `libvpx`** 输出 `YUVA420P` | **`libvpx` BSD-3-Clause + 免专利费** |
| **VP8 (8-bit)** | ✅ 硬(视 GPU) + 软 | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 硬（CDD 强制） | ⏳ 软 | Win: D3D11VA(若 GPU Profile 支持) → FFmpeg `vp8`/`libvpx` | **BSD-3 / LGPL v2.1+，免专利费** |
| **MJPEG** | ✅ 软 | ✅ 硬(探测) + 软 | ✅ 软 | ⏳ 硬/软 | ⏳ 软 | ⏳ 软 | FFmpeg `mjpeg`（自动保留 `YUVJ*` Full-Range） | **LGPL v2.1+**，专利已过期，商业友好 |
| **MPEG-4 Part 2 (`mp4v`/Xvid/DivX)** | ✅ 软 | ✅ 硬(探测) + 软 | ✅ 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | FFmpeg `mpeg4`（`raw_packet` + `extradata` 直通） | **LGPL v2.1+**，主要专利已过期 |
| **MPEG-2 / MPEG-1** | ✅ 硬(MPEG-2) + 软 | ✅ 硬(探测) + 软 | ✅ 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | Win: D3D11VA(MPEG-2) → FFmpeg `mpeg2video`/`mpeg1video` | **LGPL v2.1+**，专利已过期 |
| **WMV1 / WMV2 / WMV3 / VC-1** | ✅ 硬(WMV3/VC-1) + 软 | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | Win: D3D11VA(VC-1/WMV3) → FFmpeg `wmv1`/`wmv2`/`wmv3`/`vc1` | **LGPL v2.1+**（专利基本过期） |
| **动画 GIF（多帧视频流）** | ✅ 软 | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | FFmpeg `gif` 解码输出 `BGRA8`/`PAL8→RGBA8`（视频管线多帧播放） | **LGPL v2.1+**，LZW 专利已过期 |
| **H.266 / VVC (8-bit)** | 🟡 观察性软解 | 🟡 观察性软解 | 🟡 观察性软解 | ⏳ 软 | ⏳ 软 | ⏳ 软 | FFmpeg 7+ 原生 `vvc` 软解（不投入硬解与编码） | **LGPL v2.1+**；⚠️ 专利池早期复杂，仅作观察性兼容 |
| **Rawvideo（无压缩 AVI/NUT）** | ✅ 软 | ✅ 软 | ✅ 软 | ⏳ 软 | ⏳ 软 | ⏳ 软 | `MediaStreamReader` 透传 `codec_tag`/`pixel_format` 至 FFmpeg `rawvideo` | **LGPL v2.1+**，无专利 |
| **10-bit HEVC / AV1 / VP9 / ProRes** | ❌ 严格拦截（Wave 2） | ❌ 严格拦截（Wave 2） | ❌ 严格拦截（Wave 2） | ❌ 严格拦截 | ❌ 严格拦截 | ❌ 严格拦截 | 当前阶段显式返回 `unsupported_format`，绝不静默降精度 | 留待 Wave 2 10-bit / HDR 管线统一支持 |
| **Dolby Vision Profile 5** | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | ❌ 显式拦截 | `MediaStreamReader` 解析 `AV_PKT_DATA_DOVI_CONF` 并在 `RealClipDecodeSession` 显式拒绝，避免紫绿花屏 | 专有 IPTPQc2 空间，需 Dolby 授权（不在支持边界内） |

---

## 二、视频编码（Video Encode，当前阶段未改动，供对照）

| 视频编码 | Windows | macOS | Linux | 移动端（iOS/Android/OHOS） | 当前实现 | 许可与专利合规注意点（临时双许可） |
| --- | --- | --- | --- | --- | --- | --- |
| **H.264 (8-bit)** | ✅ 软（硬编 ⏳ `ISSUE-22`） | ✅ 软（硬编 ⏳ `ISSUE-22`） | ✅ 软 | ⏳ 硬 | [`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp) (`libx264`) | ⚠️ **`libx264` 为 GPL v2**，仅限开源/开发构建；商业闭源须优先走 OS 硬编或 `OpenH264`（BSD-2） |
| **H.265 / HEVC (8-bit)** | ✅ 软（硬编 ⏳ `ISSUE-22`） | ✅ 软（硬编 ⏳ `ISSUE-22`） | ✅ 软 | ⏳ 硬 | [`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp) (`libx265`) | ⚠️ **`libx265` 为 GPL v2**，商业闭源须走 OS 硬编（VT / MF / NVENC / MediaCodec / OHOS） |
| **AV1 / VP9 / ProRes 编码** | ⏳ 待补 | ⏳ 待补 | ⏳ 待补 | ⏳ 待补 | 未接入导出 | 未来推荐 `SVT-AV1`（**BSD-3 Clear + 免专利**）与 `libvpx`（**BSD-3 + 免专利**） |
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
| **Opus 编码** | ✅ 软 (`libopus`) | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生/软 | Apple AT Opus → FFmpeg `libopus`（优先）/ `opus` | **免专利**，**BSD-3 (`libopus`)** + **LGPL v2.1+** |
| **ALAC 编码** | ✅ 软 | ✅ 原生(AT) + 软 | ✅ 软 | ⏳ 原生/软 | Apple AT ALAC → FFmpeg `alac` | **免专利**，OS 原生 + **LGPL v2.1+** |
| **PCM (`s16le`/`f32le`) 封装与 WAV** | ✅ 原生 | ✅ 原生 | ✅ 原生 | ⏳ 原生 | MOV/MP4/MKV 内封 PCM + 44B RIFF(1-2ch) / 68B `WAVEFORMATEXTENSIBLE`(>2ch 含 `dwChannelMask`) | **免专利**，自有代码 |
| **MP3 编码** | ❌ 未接入（P2） | ❌ 未接入（P2） | ❌ 未接入 | ❌ 未接入 | 暂未接入 `libmp3lame` | `libmp3lame` 为 **LGPL v2**（动态链接可用） |
| **声道布局与下混** | ✅ 全链路 | ✅ 全链路 | ✅ 全链路 | ⏳ 共享核心 | `core::ChannelLayout` 全链路透传 + `SampleConverter` 归一化 ITU-R BS.775 下混 + `AudioMixer` C1 Soft Limiter | 自有代码 + 动态链接 **LGPL `libswresample`** |
| **实时播放输出 (Sink)** | ✅ WASAPI（含多声道掩码） | ✅ CoreAudio AudioQueue（含布局） | ⏳ PipeWire/ALSA | ⏳ AudioUnit / AAudio / OHAudio | 原生低延迟硬件回调 | 系统 API，无第三方许可负担 |

---

## 四、容器格式（Container Demux / Probe / Mux）

| 容器格式 | Demux（解封装） | Probe（探测） | Mux（封装导出） | 关键特性支持 | 许可状态 |
| --- | --- | --- | --- | --- | --- |
| **MP4 / MOV / M4A / 3GP** | ✅ 支持 | ✅ 支持 | ✅ 支持（含 `+faststart`） | Edit List `DISCARD`、Display Matrix/SAR、`stss` 关键帧索引、流级 HDR/DV Side Data、多音频编码封装 | 动态链接 **LGPL v2.1+** (`libavformat`) |
| **MKV (Matroska)** | ✅ 支持 | ✅ 支持 | ✅ 支持（`.mkv`→`matroska`） | 非 NALU 包直通、多音轨选择、字幕流（SRT/ASS/VTT）Demux、流级 HDR Side Data | 动态链接 **LGPL v2.1+** |
| **WebM** | ✅ 支持 | ✅ 支持 | ⏳ 待补（P2） | VP9 / VP8 / AV1 + Opus / Vorbis + **WebM Alpha (`alpha_mode=1` + `BlockAdditional`)** | 动态链接 **LGPL v2.1+** |
| **MPEG-TS / FLV / AVI / ASF(WMV) / NUT** | ✅ 支持 | ✅ 支持 | ❌ 非目标 | 非 NALU 包直通、33-bit 时间戳回绕展开、`rawvideo` 像素格式与 `codec_tag` 透传 | 动态链接 **LGPL v2.1+** |
| **纯音频容器（WAV / FLAC / OGG / MP3 / AIFF）** | ✅ 支持 | ✅ 支持 | ✅ WAV（44B/68B Extensible） | 跳过 `attached_pic` 专辑封面、精确声道布局保留（WAV >4GB RF64 待后续补齐） | 动态链接 **LGPL v2.1+** + 自有 WAV 写出 |
| **动图 GIF** | ✅ 支持（按视频流） | ✅ 支持 | ⏳ 待补（P2） | 多帧动图直接走视频管线解出 `BGRA8`/`RGBA8` | 动态链接 **LGPL v2.1+** |
| **广电专用容器（MXF / HLS / DASH）** | ❌ 不在目标 | ❌ 不在目标 | ❌ 不支持 | 明确排除在核心边界之外 | — |

---

## 五、像素格式（Pixel Formats）与色彩/GPU Shader 支持

> **架构约定（严格遵守禁 `libswscale` 约束）**：核心渲染与管线收敛在 **9 种 8-bit 原生格式**，全部由 Vulkan / Metal GPU 着色器与 CPU 兜底直接支持；其余边缘 8-bit 格式在 `FFmpegSoftVideoDecoder` 输出边界纯 C++ 无损归一化，零 `libswscale` 依赖；**10-bit 及以上严格显式拒绝（留待 Wave 2）**。

| 分类 | 像素格式 | Windows (Vulkan GPU) | macOS (Metal GPU) | 跨平台 CPU 兜底 | 着色器 / 处理路径 | 色彩范围与 Alpha 支持 |
| --- | --- | --- | --- | --- | --- | --- |
| **核心 8-bit YUV（2 平面）** | `NV12` | ✅ GPU 直通 | ✅ GPU 直通（+ `CVPixelBuffer` 零拷贝） | ✅ AVX2 / NEON / Scalar | 2-plane `color_convert_nv12` / `mf_convert_nv12` | Limited / Full；BT.601 / 709 / 2020 NCL + 线性 `RGBA16F` |
| **核心 8-bit YUV（3 平面）** | `YUV420P` / `YUV422P` / `YUV444P` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ SIMD(420) / Scalar(422/444) | **复用同一套 3-plane 归一化 UV 着色器**（`color_convert_yuv420p` / `mf_convert_yuv420p`） | Limited / Full；全色域矩阵 + 线性 `RGBA16F` |
| **Full-Range JPEG YUV** | `YUVJ420P` / `YUVJ422P` / `YUVJ444P` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ 支持 | 映射至 `yuv420p`/`422p`/`444p` + `ColorRange::full`，直接复用 3-plane 着色器 | 自动标记 **Full-Range**，零额外拷贝 |
| **核心 8-bit YUVA（4 平面透明视频）** | `YUVA420P` / `YUVA422P` / `YUVA444P` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ Scalar（含预乘） | **新增 4-plane 着色器**（[`color_convert_yuva.frag`](../src/yacut/platform/vulkan/shaders/color_convert_yuva.frag) / `mf_convert_yuva`） | Straight Alpha 输入 → 线性工作空间 Premultiplied Alpha 输出 |
| **核心 8-bit RGB** | `RGBA8` / `BGRA8` | ✅ GPU 直通 | ✅ GPU 直通 | ✅ 支持 | 1-plane `color_convert_rgb` / `mf_convert_rgb` | Full-Range + Straight/Premult Alpha |
| **边缘 8-bit YUV（无损归一化）** | `NV21`、`YUYV422`、`UYVY422`、`YUV440P`/`YUVJ440P`、`YUV410P`、`YUV411P`/`YUVJ411P` | ✅ 经归一化进 GPU | ✅ 经归一化进 GPU | ✅ 经归一化进 CPU | 在 `soft_video_decoder` 输出边界纯 C++ 拆包/换序为 `nv12`/`yuv422p`/`yuv444p`/`yuv420p`（零 `libswscale`） | 保留原 `ColorRange` 与矩阵信息 |
| **边缘 8-bit RGB / 灰度 / 调色板（无损归一化）** | `RGB24`/`BGR24`、`RGB0`/`BGR0`、`ARGB`/`ABGR`/`0RGB`/`0BGR`、`GBRP`/`GBRAP`、`GRAY8`/`YA8`、`PAL8` | ✅ 经归一化进 GPU | ✅ 经归一化进 GPU | ✅ 经归一化进 CPU | 在 `soft_video_decoder` 输出边界纯 C++ 归一化为 `rgba8` / `bgra8`（零 `libswscale`） | 自动设置 `MatrixCoefficients::identity`、`ColorRange::full` 及对应 Alpha 标志 |
| **10-bit / 12-bit / HDR 源格式** | `P010`、`YUV420P10LE`、`YUV422P10LE`、`YUV444P10LE`、`YUVA444P10LE`、`GBRP10LE` 等 | ❌ 严格拒绝（Wave 2） | ❌ 严格拒绝（Wave 2） | ❌ 严格拒绝（Wave 2） | 显式返回 `unsupported_format`，绝不静默截断为 8-bit | 留待 Wave 2 补齐 `R16_UNORM` / `R16G16_UNORM` 与 PQ/HLG EOTF |
| **内部渲染工作空间** | `RGBA16F`（线性预乘） / `BGRA8` / `RGBA8` | ✅ Vulkan 桌面默认 `RGBA16F` | ✅ Metal 桌面默认 `RGBA16F` | ✅ CPU 8-bit `BGRA8` | 桌面端默认线性浮点工作空间 + TPDF 抖动防色带 | 许可：100% 引擎自有代码 |
