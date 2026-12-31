# YACut.CLI 音视频、图形与色彩支持现状考察与演进评估

> **考察范围**：基于当前代码库（`hal/`、`core/`、`ffmpeg/`、`pipeline/`、`editor/`、`platform/{apple,ios,android,windows,linux,vulkan,common}/`）的源码级审计，结合项目「Agent-Native 跨平台剪辑引擎 + CLI」的定位，梳理**已支持 / 部分支持 / 不支持**能力，给出**应支持 vs 不必支持**判断与 **P0–P3 优先级**，并对 **H.265、AV1、H.266/VVC、HDR10/HDR10+、HLG、Dolby Vision** 等先进格式及双许可合规做专项评估。
>
> **许可与专利合规说明**：项目现阶段暂设 **AGPLv3 + 商业授权** 临时双许可及 `YACUT_ALLOW_GPL_CODECS` 分流门禁，**核心动因在于音视频编解码器许可证边界（如 `libx264`/`libx265` 的 GPL v2、FFmpeg 的 LGPL 动态链接约束）与受专利保护编码标准（H.264 / HEVC / AAC / AC-3 等）的商业专利合规考量**（商业闭源需优先走 OS 硬件/原生编解码并辅以 `libdav1d`/`SVT-AV1`/`libvpx`/`OpenH264` 等免专利/Permissive 软库）。
>
> **最近更新**：
> - **音频底座已落地（`36c3775`..`0774f65`）**：完成 `hal::IAudioDecoder` / `hal::IAudioEncoder` HAL、全链路 `core::ChannelLayout` 保留与 ITU-R BS.775 下混、Windows Media Foundation & Apple AudioToolbox 原生音频编解码、FFmpeg 通用音频软解/软编、多声道 `WAVEFORMATEXTENSIBLE` WAV / MKV 导出及 `AudioMixer` 软限幅（Soft Limiter）。
> - **视频解码泛化、全量像素格式（8-bit + 10-bit/12-bit）、HDR→SDR 色调映射、ProRes 与 Win/Mac 硬解已落地**：
>   - **容器与元数据**：完成 2.1 节容器 Demux/Probe（非 NALU 完整包直通、多音轨选择、字幕流探测与 Demux、流级 HDR `mdcv`/`clli` 与 Dolby Vision 元数据提取、Profile 8.4/8.1 基底层直通及 Profile 5 显式拦截）。
>   - **编解码与硬件加速**：支持 H.264 / HEVC（8/10-bit Main10）/ AV1（8/10-bit）/ VP9（8/10-bit Profile 2 含 WebM Alpha）/ VP8 / **Apple ProRes（422 / 422 HQ / LT / Proxy / 4444 Alpha）** / MJPEG / MPEG-4 / MPEG-2 / WMV1-3 / VC-1 / 动图 GIF 与观察性 H.266/VVC 软解；Windows **D3D11VA** 已支持 8-bit `NV12` 与 **10-bit `P010`**（实机 RTX 3060 Ti 验收 H.264/HEVC 8+10-bit/VP9 8+10-bit/AV1 8+10-bit）；Apple **VideoToolbox** 已支持 8-bit `NV12` 与 **10-bit `P010`（`x420`/`xf20`）零拷贝 Metal** 及 ProRes/AV1/VP9 运行期探测回落。
>   - **像素格式与色彩科学**：Vulkan（`R16_UNORM`/`R16G16_UNORM`）、Metal（`R16Unorm`/`RG16Unorm`）与 CPU 兜底全面支持 **16 种核心格式**（9 种 8-bit + 7 种 10-bit：`P010`/`YUV420P10LE`/`YUV422P10LE`/`YUV444P10LE`/`YUVA420P10LE`/`YUVA422P10LE`/`YUVA444P10LE`），零 `libswscale` 纯 C++ 归一化边缘 8-bit 及 12/16-bit（`YUV*12LE`/`16LE`/`P210LE`/`P410LE`/`P016LE`/`GRAY10-16LE`）；在 [`color_math.hpp`](../src/yacut/core/color_math.hpp)、Vulkan GLSL、Metal MSL 与 CPU 统一落地 **PQ (ST 2084) EOTF、HLG (ARIB STD-B67 + BT.2100 OOTF)、ITU-R BT.2390 EETF（203 nits SDR 白基准）HDR→SDR 色调映射与 BT.2020→BT.709 亮度保持色域裁剪**（当前合成与编码统一转入 SDR / 线性 BT.709 工作空间，HDR 直通输出留待后续）；修复全部 3 个图片解码器将 sRGB 图片误标 `TransferFunction::sdr` 的问题。
> - **全平台硬件编解码、许可分流软编（SVT-AV1/OpenH264/VP9/ProRes）、WebM/MP3 导出与 Linux 音频输出已落地**：
>   - **硬件视频编码 & 许可分流**：`YACutExporter` 已接入 `BackendRegistry(BackendKind::encoder)`；新增 Apple 原生 [`videotoolbox_encoder.cpp`](../src/yacut/platform/apple/videotoolbox_encoder.cpp)（H.264 / HEVC 8&10-bit / **ProRes 422·HQ·LT·Proxy** / AV1 M3+ 探测）与 Windows/Linux 统一 [`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)（Win: NVENC/QSV 含 VP9/AMF/MF；Linux: NVENC/VA-API 含 VP9/V4L2 M2M）；新增 `YACUT_ALLOW_GPL_CODECS` 许可分流门禁，商业闭源无 GPU 软编走 `SVT-AV1` / `OpenH264` / `libvpx-vp9` / `prores_ks`。
>   - **容器与音频补齐**：打通 **WebM（VP9/AV1 + Opus）**、**MOV（ProRes 422/HQ/LT/Proxy）**、**MP4/MKV（AV1）** 与 **MP3（`libmp3lame` LGPL）** 导出；动图 **GIF 导出明确降为非目标**；Windows D3D11VA 补齐 MJPEG/MPEG-4 探测，Windows MF 补齐 Opus/ALAC 编码探测；Linux 落地 [`linux_hw_video_decoder.cpp`](../src/yacut/ffmpeg/linux_hw_video_decoder.cpp)（NVDEC/VA-API/V4L2 M2M）与 [`alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp)（`libasound.so.2` 动态加载，透明兼容 PipeWire/PulseAudio/嵌入式 ALSA），并支持无声卡环境静音播放自动降级。
> - **完整 10-bit HDR 闭环（含监视器直通预览）、硬件零拷贝直通、WebP 图片编码与图片/动图长尾兼容已落地**：
>   - **10-bit HDR 编辑、监视器直通预览与导出闭环**：`EditorConfig` 新增 `WorkingColorSpace`（`bt709_sdr` 默认 / `display_p3` / `bt2020_hdr`），Metal/Vulkan 在 `bt2020_hdr + RGBA16F` 模式下保留线性 HDR 高光（`nits / 203.0`，不做 BT.2390 压缩）并支持 GPU 10-bit **`P010`** 回读（含 PQ / HLG OETF 与工作→输出色域 3×3 矩阵）；`Muxer` 支持写回容器 `mdcv` / `clli` 静态 HDR 元数据；全部视频编码器复用 `color_math::rgb_to_yuv_fixed_q8` 补齐 **BT.2020 NCL** 矩阵；**HDR 监视器直通预览**已落地——macOS 端 [`cocoa_window.mm`](../src/yacut/platform/macos/cocoa_window.mm) 支持 **Metal EDR**（`CAMetalLayer` `MTLPixelFormatRGBA16Float` + `wantsExtendedDynamicRangeContent` + `ExtendedLinearITUR_2020`/`DisplayP3`/`SRGB`，SDR 屏自动 BT.2390 软滚降），Win/Linux 端 [`vulkan_swapchain.cpp`](../src/yacut/platform/vulkan/vulkan_swapchain.cpp) + [`present.frag`](../src/yacut/platform/vulkan/shaders/present.frag) 支持 **Vulkan HDR10**（`A2B10G10R10_UNORM` + `HDR10_ST2084_EXT` + `VK_EXT_hdr_metadata`）与 **scRGB**（`R16G16B16A16_SFLOAT` + `EXTENDED_SRGB_LINEAR_EXT`）动态协商（预览程序支持 `--hdr`）。
>   - **硬件零拷贝直通**：落地 Apple **`Metal → IOSurface CVPixelBuffer → VideoToolbox`** 导出零回读直通（NV12 / P010 / P210，macOS arm64 实机验证）、Windows **`D3D11VA ↔ Vulkan`**（`IDXGIResource1` NT 句柄 + `VK_KHR_external_memory_win32`）与 Linux **`VA-API DMA-BUF ↔ Vulkan`**（`AV_PIX_FMT_DRM_PRIME` + `VK_EXT_external_memory_dma_buf`）外部显存零拷贝导入（均支持不可用时自动无缝回落 CPU 拷贝）。
>   - **图片编码（含 WebP）与动图长尾兼容**：`hal::ImageEncodeFormat` / `YACutGrabber` / `MediaGrabber` 新增 **WebP 图片编码**（[`soft_image_encoder.cpp`](../src/yacut/ffmpeg/soft_image_encoder.cpp) 优先 FFmpeg `libwebp` 有损+Alpha/无损，无 `libwebp` 时自动回落内置纯 C++ RFC 9649 无损 `VP8L` 编码器，Contact Sheet 与抽帧直接可用 `.webp`）；新增纯 C++20 零依赖 ICC v2/v4 解析与转换模块 [`icc_profile.cpp`](../src/yacut/core/icc_profile.cpp)（`XYZ`/`curv`/`para` 0–4 + Bradford D50→D65 适配）并接入 `FFmpegSoftImageDecoder`；加固 `soft_image_decoder.cpp` 对 `.heic`/`.avif` 多流主图挑选与 10-bit `YUV*10LE`/`YUVA*10LE`/`GBRP10LE` + HDR/CICP 解码；补齐 **APNG** 与自研纯 C++ RIFF `ANIM`/`ANMF` 合成器 [`animated_webp.cpp`](../src/yacut/ffmpeg/animated_webp.cpp) 驱动的 **Animated WebP** 多帧时间轴播放与精确 Seek。
>   - **实机验证**：macOS arm64 实机全量单测 **623/623** 与引擎烟测/压测 **35/35** 通过（`-Werror` 零告警）。
> - **Lottie 动效矢量、带 Alpha 透明视频导出与 ACES 2.0 / OpenColorIO v2 色彩管线已落地**：
>   - **Lottie 矢量动画**：通过 MIT 源码引入 **ThorVG v1.0.0**（`third_party/thorvg`，静态目标 `yacut_thorvg`，移除全局 `operator new/delete` 覆写），新增 [`lottie_decoder.hpp`](../src/yacut/pipeline/lottie_decoder.hpp) / [`lottie_decoder.cpp`](../src/yacut/pipeline/lottie_decoder.cpp)（`probe_lottie_file` / `LottieAnimationDecoder` / `LottieImageDecoder`）并无缝接入 `probe_media`、`IImageDecoder` 与 `RealClipDecodeSession`，支持多帧时间轴精确渲染、Seek、变速、倒放、透明叠加与导出。
>   - **带 Alpha 透明视频导出**：新增 `ExportVideoOptions::preserve_alpha`、`VideoProfile::{prores_4444, prores_4444_xq}` 与显式 `ReadbackTarget::unpremultiply_alpha`（保持默认预乘回读兼容，开启透明导出时清空透明画布并在 Vulkan/Metal/CPU 反预乘为 Straight Alpha）；落地 **ProRes 4444 / 4444 XQ（`.mov`）**（`ap4h`/`ap4x`，`prores_ks` `YUVA444P10LE` 完整 10-bit Alpha 与 Apple VideoToolbox 原生编码）、**WebM / MKV VP9 Alpha（`.webm`/`.mkv`）**（双路同步 `libvpx-vp9` RGB + 全范围灰度 Alpha、`alpha_mode=1` + 8B BE `BlockAddID=1` 附加包）与 **macOS VideoToolbox HEVC with Alpha（`.mov`）**（`'muxa'` + `32BGRA`）。
>   - **ACES 2.0 + Bradford CAT + 桌面端 OpenColorIO v2（BSD-3）+ `.cube` 3D LUT**：新增 `WorkingColorSpace::aces_cg`（强制 `RGBA16F` AP1 线性）、[`color_math.hpp`](../src/yacut/core/color_math.hpp) 升级 **Bradford CAT（D65↔D60）** 与精确 **ACEScct（S-2016-001）** 及相机广色域/Log 枚举；落地 [`cube_lut.cpp`](../src/yacut/core/cube_lut.cpp)（`.cube` 解析 + 哈希 + CPU 三线性插值）、[`color_management.cpp`](../src/yacut/core/color_management.cpp)（显式 `ColorManagementConfig` 输入/输出色彩契约 + 跨平台轻量 `BuiltinColorBackend`）与桌面专属 [`ocio_color_backend.cpp`](../src/yacut/core/ocio_color_backend.cpp)（**OpenColorIO v2.5 BSD-3**，CMake `YACUT_ENABLE_OCIO=ON` 自动探测且 `NOT IOS AND NOT ANDROID` 自动跳过移动端；支持内置 **ACES 2.0 Studio/CG 配置**、外部 `.ocio` 配置、Look + `.cube` 串联与 **ACEScct Log Shaper + 65³ float 3D LUT** 烘焙缓存），并全链路接入 Vulkan（全部 4 个 GLSL 色转 Shader `binding = 4` `sampler3D` + 3D 纹理缓存 + `vulkan_readback.cpp` 保留 ACEScg 负值后执行 ODT）、Metal 与 CPU。
>   - **实机验证**：Windows + RTX 3060 Ti 实机（含真实 OCIO v2.5.2 ACES 2.0 与 Vulkan 硬件 3D LUT 管线）通过全量单测 **642/642** 与引擎烟测/压测 **35/35**（`-Werror` 零告警）；此前 macOS arm64 实机已通过 **623/623** 单测与 **35/35** 压测。
> - **移动端原生后端（iOS 15+ 与 Android 8.0+）已落地**：iOS 15+ 复用 `platform/apple/`（VideoToolbox 硬编硬解 8/10-bit 零拷贝 Metal + AudioToolbox + ImageIO）并补齐 `platform/ios/`（[`ios_video_surface.mm`](../src/yacut/platform/ios/ios_video_surface.mm) + [`ios_audio_output.mm`](../src/yacut/platform/ios/ios_audio_output.mm)）；Android 8.0+（API 26+）落地 `platform/android/`（[`mediacodec_video_decoder.cpp`](../src/yacut/platform/android/mediacodec_video_decoder.cpp) H.264/HEVC/VP9/AV1 与 [`mediacodec_video_encoder.cpp`](../src/yacut/platform/android/mediacodec_video_encoder.cpp) H.264/HEVC，不支持或失效时自动回落纯 LGPL FFmpeg；[`aaudio_audio_output.cpp`](../src/yacut/platform/android/aaudio_audio_output.cpp) 与 [`android_video_surface.cpp`](../src/yacut/platform/android/android_video_surface.cpp) Vulkan/CPU 上屏）。仅余鸿蒙 OHOS AVCodec 与 Android `AHardwareBuffer` 外部纹理零拷贝待后续演进。
> - **全平台格式与许可汇总表**：详见独立归档文档 [`media_format_support_matrix.md`](media_format_support_matrix.md) 与 [`video_encoding_plan.md`](video_encoding_plan.md)。

---

## 一、核心诊断摘要（实锤发现）

当前引擎的**架构骨架、音频底座（含 Linux ALSA/PipeWire 输出）、全格式 8/10-bit 视频解码、色彩科学（PQ/HLG EOTF + BT.2390 HDR→SDR）、桌面/嵌入式全平台硬件编解码与许可分流软编（H.264/HEVC/AV1/VP9/ProRes + WebM/MP3 导出）及容器探测底座已全部夯实**，原审计 5 个高危断层中 **4 项（音频、视频解码/像素格式、10-bit & HDR 解码管线、桌面/Linux 硬件编解码与许可分流）均已落地**，剩余中长期演进项聚焦于移动端与高阶 HDR/图片能力：

> [!CAUTION]
> **核心硬缺口追踪（4 项已落地，剩余中长期演进）：**
> 1. ~~**音频解码白名单极窄**~~ — **✅ 已解决（`36c3775`..`0774f65`，并补齐 MP3 编码、Win MF Opus/ALAC 探测与 Linux ALSA/PipeWire 输出）**：已引入 `hal::IAudioDecoder` / `hal::IAudioEncoder` 与 `core::ChannelLayout`；优先走 Windows Media Foundation / Apple AudioToolbox 原生编解码，自动回落通用 [`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp)（内置 `SwrContext` 转 `FLTP` + BS.775 下混），全面打通 WAV/PCM、Opus、FLAC、ALAC、Vorbis、MP3、AC-3/E-AC-3、DTS、WMA、AMR 读写与多声道布局保留；`AudioMixer` 已升级软限幅（Soft Limiter）。
> 2. ~~**10-bit 视频与手机 HDR 素材打不开**~~ — **✅ 已完整闭环（解码 + 线性 BT.2020 HDR / ACES 2.0 合成 + Metal EDR / Vulkan HDR10 直通预览 + 10-bit P010/IOSurface 零回读导出 + `mdcv`/`clli` 写盘全通）**：`EditorConfig` 支持 `WorkingColorSpace::{bt709_sdr, display_p3, bt2020_hdr, aces_cg}`；默认 `bt709_sdr` 经 PQ/HLG + BT.2390 映射至 SDR，开启 `bt2020_hdr` 在 `RGBA16F` 保留线性 HDR 高光，开启 `aces_cg` 强制 `RGBA16F` 并经桌面端 OpenColorIO v2（内置 ACES 2.0 / 外部 `.ocio` / `.cube` 3D LUT + ACEScct Log Shaper 65³ 3D LUT）驱动 IDT/ODT；预览侧支持 macOS Metal EDR 与 Win/Linux Vulkan HDR10/scRGB SwapChain 直通上屏（SDR 屏自动 BT.2390 软滚降），导出侧经 Metal/Vulkan 10-bit `P010`（或 Apple IOSurface 零拷贝直通 VideoToolbox）编码并经 `Muxer` 写回 `mdcv`/`clli`；Dolby Vision Profile 8.4/8.1 无缝走基底层，Profile 5 显式拦截。
> 3. ~~**视频解码只认 H.264 / HEVC**~~ — **✅ 已解决**：已打通 `BitstreamFormat::raw_packet` 非 NALU 透传、Windows D3D11VA（含 MJPEG/MPEG-4 探测与 Vulkan 外部显存导入）、Apple VideoToolbox 与 Linux NVDEC/VA-API（含 DMA-BUF→Vulkan 零拷贝）/V4L2 M2M 硬解，以及通用 [`soft_video_decoder.cpp`](../src/yacut/ffmpeg/soft_video_decoder.cpp)（AV1/`libdav1d`、VP9/VP8 含 WebM Alpha/`libvpx`、**ProRes 422/4444 Alpha**、MJPEG、MPEG-4/2/1、WMV1-3/VC-1、**GIF / APNG / Animated WebP**、观察性 H.266/VVC）及全部 8-bit/10-bit 像素格式与 4-plane YUVA Shader。
> 4. ~~**视频硬编全空与 GPL 编码雷区**~~ — **✅ 已解决（桌面 + 嵌入式 Linux 全面落地，含 Apple 导出零回读直通）**：`YACutExporter` 已接入 `BackendRegistry(BackendKind::encoder)`；Apple 原生 VideoToolbox（H.264/HEVC 8&10-bit/ProRes/AV1 探测 + Metal IOSurface 零拷贝直通）、Windows（NVENC/QSV 含 VP9/AMF/MF）与 Linux（NVENC/VA-API 含 VP9/V4L2 M2M）硬件视频编码器已落地；通过 `YACUT_ALLOW_GPL_CODECS` 开关隔离 GPL `libx264`/`libx265`，商业无 GPU 走 `SVT-AV1`/`OpenH264`/`libvpx-vp9`/`prores_ks`；并完成 WebM（VP9/AV1+Opus）与 MOV（ProRes）导出。
> 5. **剩余中长期演进**：鸿蒙（OHOS）原生硬编硬解与音频输出、Android `AHardwareBuffer` 外部纹理零拷贝 / `AImageDecoder`、音频进阶 DSP（Audio Ducking 等）与 Mask/调节层管线（iOS 15+ VideoToolbox/AudioToolbox 与 Android 8.0+ `AMediaCodec`/`AAudio`、文字/字幕轨渲染及静音/波形分析均已落地）。

---

## 二、分维度现状盘点

### 1. 容器格式（Demux / Probe / Mux）

| 维度 | 类别/格式 | 当前状态 | 代码依据与细节 | 应支持？ | 优先级 |
| --- | --- | --- | --- | --- | --- |
| **解封装 (Demux)** | MP4 / MOV / M4A / 3GP | ✅ 已支持 | [`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp) 支持 `avcC`/`hvcC`、Edit List `DISCARD`、Display Matrix、SAR、`stss` 关键帧索引 | 应支持（核心） | 已有 |
| **解封装 (Demux)** | MKV / WebM / MPEG-TS / FLV / AVI / ASF(WMV) / GIF | ✅ 已支持 | [`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp) 已支持 `BitstreamFormat::raw_packet` 非 NALU 直通、原始 `extradata`、`codec_tag`/`pixel_format` 与 `AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL`（WebM Alpha）透传，上下游音视频全通 | 核心 | 已有 |
| **解封装 (Demux)** | 纯音频容器（WAV / FLAC / OGG / MP3 / AIFF） | ✅ 已支持 | `MediaStreamReader` + `hal::IAudioDecoder`（平台原生 MF/AudioToolbox 优先 + FFmpeg 通用软解兜底）已完整支持读取与 `ChannelLayout` 透传 | 核心 | 已有 |
| **解封装 (Demux)** | 字幕流与多轨流选择（`subtitle` / 多音轨） | ✅ 已支持（Demux/Probe） | [`file_probe.cpp`](../src/yacut/ffmpeg/file_probe.cpp) / [`media_probe.cpp`](../src/yacut/editor/media_probe.cpp) 暴露全部 `audio_streams` 与 `subtitle_streams`（含语言/标题/默认标记）；`MediaStreamReader` 支持 `selected_audio_stream` / `selected_subtitle_stream` 精确选轨与 `StreamKind::subtitle` 原始包读取（字幕渲染归 2.4 文字引擎） | 核心 | 已有 |
| **解封装 (Demux)** | 容器流级 HDR Side Data（`mdcv`/`clli`/`dovi`） | ✅ 已支持（Demux/Probe） | [`color_mapping.hpp`](../src/yacut/ffmpeg/color_mapping.hpp) + [`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp) + [`file_probe.cpp`](../src/yacut/ffmpeg/file_probe.cpp) 已提取 `AVCodecParameters::coded_side_data` 为 `HdrStaticMetadata` / `DolbyVisionInfo` / `OwnedSideData`，并显式拦截 Dolby Vision Profile 5 | 核心 | 已有 |
| **封装导出 (Mux)** | MP4 / MOV / M4A（含 `+faststart`） | ✅ 已支持 | [`muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp) 音频侧支持 `aac`/`mp3`/`flac`/`opus`/`alac`/`pcm_s16le`/`pcm_f32le` 与 `ChannelLayout` 透传；视频侧支持 H.264 / HEVC / AV1 / ProRes（MOV 四字符 tag）与 **HDR 静态元数据 `mdcv`/`clli` 写回** | 核心 | 已有 |
| **封装导出 (Mux)** | WAV（PCM s16le / f32le，含多声道）+ MP3 | ✅ 已支持 | [`exporter.cpp`](../src/yacut/editor/exporter.cpp) 与 [`media_extract.cpp`](../src/yacut/editor/media_extract.cpp) 支持 1–2ch 标准 44B RIFF 与 >2ch/自定义布局 68B `WAVEFORMATEXTENSIBLE`（含声道掩码），及 `.mp3`（`libmp3lame`）纯音频导出（WAV >4GB RF64 待按需补） | 核心 | 已有 |
| **封装导出 (Mux)** | MKV / WebM 导出 | ✅ 已支持 | [`exporter.cpp`](../src/yacut/editor/exporter.cpp) + [`muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp) 已支持 `.mkv`（`matroska`）与 `.webm`（VP9 / AV1 + Opus）全链路导出 | 核心 | 已有 |
| **封装导出 (Mux)** | 动图 GIF 导出 | ❌ 非目标 | 动图 GIF 仅支持作为视频流读取解码，导出明确列为非目标 | **非目标** | 不做 |
| **封装导出 (Mux)** | MXF / Broadcast TS / HLS / DASH 切片 | ❌ 不支持 | 非个人/Agent 剪辑高频诉求（可由外围工具转封装） | **暂不必支持** | P3/不做 |

---

### 2. 视频编解码、像素格式与硬件加速

| 类别 | 格式/特性 | 当前状态 | 代码依据与细节 | 应支持？ | 优先级 |
| --- | --- | --- | --- | --- | --- |
| **解码** | H.264 / AVC（8-bit 4:2:0 / 4:2:2 / 4:4:4） | ✅ 已支持 | Windows D3D11VA 硬解 + macOS VideoToolbox 硬解 + FFmpeg 软解回落（支持 AVCC / AnnexB、分层 B 帧、Open-GOP、长 GOP 倒放） | 核心 | 已有 |
| **解码** | **H.265 / HEVC（8-bit）** | ✅ 已支持 | Windows D3D11VA 硬解 + macOS VideoToolbox 硬解 + FFmpeg 软解回落（支持 HVCC / AnnexB） | 核心 | 已有 |
| **解码** | **H.265 / HEVC（10-bit Main10，含 HDR10 / HLG / DV 8.x）** | ✅ 已支持 | Windows D3D11VA（`HEVC_VLD_MAIN10` 输出 `P010`，实机 RTX 3060 Ti 验收）+ macOS VideoToolbox（`x420`/`xf20` 零拷贝 Metal）+ FFmpeg 软解回落，经 Vulkan/Metal/CPU PQ/HLG + BT.2390 映射至 SDR/线性 BT.709 | 核心 | 已有 |
| **解码** | **AV1（8-bit / 10-bit）** | ✅ 已支持 | Windows D3D11VA（8/10-bit `NV12`/`P010`，实机验收）+ macOS M3+ VideoToolbox 探测 + `libdav1d`（BSD-2）软解回落 | 核心 | 已有 |
| **解码** | **VP9 / VP8（8/10-bit Profile 2，含 WebM Alpha）** | ✅ 已支持 | 普通 VP9 8/10-bit 优先 Windows D3D11VA（`VP9_VLD_10BIT_PROFILE2` 输出 `P010`）/ macOS VideoToolbox 硬解；WebM Alpha（`alpha_mode=1` + `BlockAdditional`）自动走 `libvpx-vp9`/`libvpx` 输出 `YUVA420P` 进 GPU 4-plane Shader | 核心 | 已有 |
| **解码** | **ProRes（422 / 422 HQ / LT / Proxy / 4444 / 4444 XQ Alpha，10-bit）** | ✅ 已支持 | macOS Apple Silicon 优先 VideoToolbox 硬件探测（`apch`/`apcn`/`apcs`/`apco` 输出 `P010`）；跨平台及 ProRes 4444 Alpha 自动走 LGPL FFmpeg `prores` 输出 `YUV422P10LE` / `YUVA444P10LE` 直通 GPU 3/4-plane `R16_UNORM` Shader | 核心 | 已有 |
| **解码** | 常见老旧/过渡格式（MJPEG / MPEG-4 / MPEG-2 / MPEG-1 / WMV1-3 / VC-1 / 动图 GIF） | ✅ 已支持 | Windows D3D11VA 硬解（MPEG-2 / VC-1 / WMV3，视 GPU Profile）+ 通用 FFmpeg 软解回落；支持 `YUVJ*` Full-Range 与 `rawvideo` 容器像素格式 | 核心 | 已有 |
| **解码** | **H.266 / VVC（8/10-bit）** | 🟡 观察性软解支持 | [`soft_video_decoder.cpp`](../src/yacut/ffmpeg/soft_video_decoder.cpp) 已放开 FFmpeg 7+ 原生 `vvc`/`h266` 软解（含 10-bit，不投入硬解与编码） | 观察性支持 | 已有（软解） |
| **解码** | **像素格式扩展（全量 8-bit + 10-bit + 12/16-bit 归一化）**：`NV12`/`P010`、`YUV420P/422P/444P`（8/10-bit）、`YUVJ*`、`YUVA420P/422P/444P`（8/10-bit）、`YUV*12LE/16LE`/`P210LE`/`P410LE`/`P016LE`/`GRAY10-16LE` 等 | ✅ 已支持 | Vulkan（`R16_UNORM`/`R16G16_UNORM`）& Metal（`R16Unorm`/`RG16Unorm`）及 CPU 兜底直通 **16 种核心 8/10-bit 格式**（`sample_scale` 统一兼容 8-bit / P010 MSB / 10-bit LSB，零额外 Shader 文件）；其余边缘 8-bit 与 12/16-bit 在解码边界纯 C++ 归一化（零 `libswscale`） | 核心 | 已有 |
| **编码** | H.264（硬件优先 + 许可分流软编） | ✅ 已支持 | Apple VideoToolbox / Win(NVENC/QSV/AMF/MF) / Linux(NVENC/VA-API/V4L2 M2M) 硬编优先；软编按 `YACUT_ALLOW_GPL_CODECS` 分流 `libx264`（开源）vs `libopenh264`（商业） | 核心 | 已有 |
| **编码** | **H.265 / HEVC（8-bit & 10-bit Main10）** | ✅ 已支持 | Apple VideoToolbox（8/10-bit Main10 实机验收）/ Win(NVENC/QSV/AMF/MF) / Linux(NVENC/VA-API/V4L2 M2M) 硬编优先；开源 8-bit 软编 `libx265`，商业无硬编显式拒绝；`Muxer` 已支持 HDR `mdcv`/`clli` 静态元数据写回 | 核心 | 已有 |
| **编码** | **AV1 编码（硬编探测 + SVT-AV1 主力软编）** | ✅ 已支持 | Apple VT(M3+ 探测) / Win(NVENC/QSV/AMF/MF) / Linux(NVENC/VA-API) → **`libsvtav1`（BSD-3 免专利）**，已打通 MP4 / MKV / WebM 封装往返 | 核心 | 已有 |
| **编码** | **VP9 编码（硬编探测 + `libvpx-vp9`）** | ✅ 已支持 | Win(`vp9_qsv`) / Linux(`vp9_vaapi`/`vp9_qsv`) 探测 → **`libvpx-vp9`（BSD-3 免专利，8/10-bit）**，已打通 WebM（VP9+Opus）导出 | 核心 | 已有 |
| **编码** | **Apple ProRes 编码（422 / HQ / LT / Proxy）** | ✅ 已支持 | Apple VideoToolbox 原生 10-bit P210 硬件编码（macOS arm64 实机验收）→ 跨平台 LGPL `prores_ks`（`YUV422P10LE`），已打通 MOV 导出 | 核心 | 已有 |
| **编码** | **带 Alpha 透明视频导出**（ProRes 4444 / 4444 XQ、WebM/MKV VP9 Alpha、macOS HEVC Alpha） | ✅ 已支持 | `ExportVideoOptions::preserve_alpha` + `ReadbackTarget::unpremultiply_alpha` 显式 Straight Alpha 反预乘；落地 **ProRes 4444/XQ**（`prores_ks` `YUVA444P10LE` `ap4h`/`ap4x` 与 Apple VT 原生）、**WebM/MKV VP9 Alpha**（双路同步 `libvpx-vp9` + `alpha_mode=1` + `BlockAdditional`）与 **macOS VideoToolbox HEVC Alpha**（`'muxa'` + `32BGRA`） | 按需支持 | 已有 |
| **编码** | **H.266 / VVC 编码** | ❌ 不支持 | 编码极慢、生态/播放器/浏览器支持率极低、专利池复杂 | **当前不必支持** | **不做/P3** |
| **硬件加速** | macOS VideoToolbox 硬解与硬编（8/10-bit/ProRes + 零拷贝 Metal） | ✅ 已支持（实机验收） | 硬解支持 8/10-bit `NV12`/`P010` 零拷贝 Metal 及 ProRes/VP9/AV1 探测；硬编支持 H.264 / HEVC(8/10-bit Main10) / ProRes / AV1 探测及 `Metal → IOSurface → VideoToolbox` 零回读直通（macOS arm64 全量单测 **623/623** 通过） | 已有 | 已有 |
| **硬件加速** | **Windows 硬件编解码（D3D11VA 8/10-bit + NVENC/QSV/AMF/MF）** | ✅ 已支持（含零拷贝） | [`d3d11va_video_decoder.cpp`](../src/yacut/ffmpeg/d3d11va_video_decoder.cpp)（8/10-bit，含 MJPEG/MPEG-4 探测与 `D3D11VA ↔ Vulkan` `VK_KHR_external_memory_win32` 外部显存零拷贝导入）+ [`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)（NVENC → QSV 含 VP9 → AMF → MF） | 已有 | 已有 |
| **硬件加速** | **Linux（桌面 & 嵌入式）硬件编解码（NVDEC/NVENC / VA-API / V4L2 M2M）** | ✅ 已落地（待宿主机回归） | [`linux_hw_video_decoder.cpp`](../src/yacut/ffmpeg/linux_hw_video_decoder.cpp) + [`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp) + [`linux_backends.cpp`](../src/yacut/platform/linux/linux_backends.cpp) 已落地 | 已有（待宿主机实测） | 已有 |
| **硬件加速** | **移动端硬件编解码**（iOS VideoToolbox / Android `AMediaCodec` / OHOS AVCodec） | 🟡 iOS + Android 已落地（OHOS 待补） | **iOS 15+**：复用 [`platform/apple/`](../src/yacut/platform/apple/) VideoToolbox 硬解（8/10-bit 零拷贝 Metal）与硬编；**Android 8.0+**：已落地 [`mediacodec_video_decoder.cpp`](../src/yacut/platform/android/mediacodec_video_decoder.cpp)（H.264/HEVC/VP9/AV1，失败自动回落纯 LGPL FFmpeg）与 [`mediacodec_video_encoder.cpp`](../src/yacut/platform/android/mediacodec_video_encoder.cpp)（H.264/HEVC 硬编，`AHardwareBuffer` 零拷贝留待后续）；**OHOS** AVCodec 随鸿蒙平台推进补齐 | 已有（iOS/Android）；OHOS 随平台补齐 | **OHOS P2** |
| **专业/冷门** | CinemaDNG / RED R3D / ARRI RAW / BRAW / AVCHD 隔行扫描（Interlaced） | ❌ 不支持 | 电影机 RAW 属专业 DI 领域（DaVinci Resolve 范畴）；隔行扫描仅需按需加去隔行滤镜 | **电影机 RAW 不必支持**；去隔行视脏素材情况低优考虑 | **不做/P3** |

#### 2.2 视频硬/软架构、各平台硬件编解码集合与许可证/专利合规评估

**1. 现状：硬软分工与隐藏的许可证雷区**
- **解码（已落地双桌面端硬件能力探测 + 通用软解自动回落）**：`hal::IVideoDecoder` 已新增 `supports_codec()` 运行期能力探测与 `hardware_accelerated` 标记；`RealClipDecodeSession` 优先经 `BackendRegistry` 探测硬解后端并在不支持编码、携带 Alpha、低于硬件最小分辨率或解码失败时无感回落通用 [`soft_video_decoder.cpp`](../src/yacut/ffmpeg/soft_video_decoder.cpp)：
  - **Windows**：已落地 [`d3d11va_video_decoder.cpp`](../src/yacut/ffmpeg/d3d11va_video_decoder.cpp)（`"windows_d3d11va_video_decoder"`，经 `ID3D11VideoDevice` 枚举 GPU Profile GUID 绕开微软商店 HEVC/AV1/VP9 扩展，已在 RTX 3060 Ti 实机通过 H.264/HEVC/VP9/AV1 硬解及软解回落验收）。
  - **macOS**：[`videotoolbox_decoder.cpp`](../src/yacut/platform/apple/videotoolbox_decoder.cpp) 已支持 H.264/HEVC 8/10-bit 零拷贝 Metal，并扩展 ProRes/VP9/AV1/MPEG-4/MPEG-2/MJPEG 运行期 `VTIsHardwareDecodeSupported` 探测（已在真实 macOS arm64 宿主通过全量单测与压测验证）。
  - **Linux**：已落地 [`linux_hw_video_decoder.cpp`](../src/yacut/ffmpeg/linux_hw_video_decoder.cpp)（NVDEC / VA-API 含 DMA-BUF→Vulkan 零拷贝 / V4L2 M2M，待 Linux 宿主实机回归）。
  - **移动端（iOS 15+ & Android 8.0+ 已落地，OHOS 待补）**：iOS 15+ 复用 [`videotoolbox_decoder.cpp`](../src/yacut/platform/apple/videotoolbox_decoder.cpp)（8/10-bit 零拷贝 Metal）；Android 8.0+ 已落地 [`mediacodec_video_decoder.cpp`](../src/yacut/platform/android/mediacodec_video_decoder.cpp)（H.264/HEVC/VP9/AV1，不支持或会话失效时自动回落纯 LGPL FFmpeg 软解，含 `libdav1d`、`libvpx`、观察性 `vvc`）；仅余鸿蒙 OHOS AVCodec 硬解待随平台推进补齐。
- **编码（已落地桌面、嵌入式与 iOS/Android 硬编优先与许可分流软编）**：[`exporter.cpp`](../src/yacut/editor/exporter.cpp) 已接入 `BackendRegistry(BackendKind::encoder)`，按平台优先级自动选用 Apple VideoToolbox（macOS/iOS：H.264/HEVC 8&10-bit/ProRes/AV1 探测）、Android NDK `AMediaCodec`（[`mediacodec_video_encoder.cpp`](../src/yacut/platform/android/mediacodec_video_encoder.cpp)：H.264/HEVC 硬编）、Windows（NVENC/QSV 含 VP9/AMF/MF）与 Linux（NVENC/VA-API 含 VP9/V4L2 M2M），不可用时按 `YACUT_ALLOW_GPL_CODECS` 许可开关回落至合规软编（商业闭源走 `SVT-AV1` / `OpenH264` / `libvpx-vp9` / `prores_ks`，编译期彻底屏蔽 GPL `libx264`/`libx265`）。

**2. 各平台硬件视频编解码 API 支持集合**

| 平台与原生/硬件 API | 硬件**解码**支持集合 | 硬件**编码**支持集合 | 零拷贝互操作与避坑要点 |
| --- | --- | --- | --- |
| **macOS / iOS**<br>`VideoToolbox` | H.264 (8-bit)、HEVC (8/10-bit 4:2:0；M1+ 支持 4:2:2 10-bit)、ProRes (M1 Pro/Max/Ultra+ 专用引擎)、VP9 (macOS 11+)、**AV1 (Apple Silicon M3+ / A17 Pro+)** | H.264、HEVC (8/10-bit，支持 **HEVC Alpha**)、ProRes (422/4444，M1 Pro+ 硬件) | `CVPixelBuffer (IOSurface)` → `CVMetalTextureCache` 零拷贝（8-bit 与 10-bit `x420`/`xf20` 均已落地），且支持 `Metal → IOSurface → VideoToolbox` 零回读导出。**无 AV1 / VP9 硬编**。 |
| **Windows**<br>`Vulkan Video` / `D3D11VA` / `Media Foundation` (MFT) / 厂商 SDK (NVENC/QSV/AMF) | H.264、HEVC (8/10-bit)、VP9 (8/10-bit)、**AV1 (8/10-bit，RTX 30+/RX 6000+/Intel 11th+)** | H.264、HEVC (8/10-bit)、**AV1 (RTX 40+/RX 7000+/Intel Arc)** | **强烈避坑**：Windows **解码不要只用 MF HEVC MFT**（未购买微软商店 HEVC 扩展会失败），应优先 **`Vulkan Video`（`VK_KHR_video_decode_*`，原生零拷贝进现有 Vulkan 管线）** 或 `D3D11VA`（经 `VK_KHR_external_memory_win32` 导入）；编码优先 MF 硬件 MFT / NVENC / Vulkan Video Encode。 |
| **Android**<br>NDK `AMediaCodec` | **CDD 强制**：H.264、HEVC (8-bit，中高端 10-bit)、VP8/VP9、**AV1 (Android 14+ 强制，新芯片硬解/旧芯片内置 libdav1d)** | H.264、HEVC (8/10-bit)、VP8/VP9（部分）、AV1（最新旗舰 SoC） | 当前已落地 `AMediaCodec` CPU-buffer 硬解（H.264/HEVC/VP9/AV1）与硬编（H.264/HEVC）及 LGPL FFmpeg 自动回落（已处理 stride/slice-height/crop 裁剪与 `AMEDIACODEC_ERROR_RECLAIMED` 恢复）；`AImageReader` → `AHardwareBuffer` → Vulkan 外部内存零拷贝留待后续优化。 |
| **鸿蒙 NEXT / OHOS**<br>`AVCodec Kit` (`OH_VideoDecoder`/`Encoder`) | H.264、HEVC (8/10-bit，含 HDR Vivid / HLG / PQ) | H.264、HEVC (8/10-bit HDR) | `OHNativeWindow` / `OH_NativeBuffer` → Vulkan 零拷贝。AV1 / VP9 硬件覆盖有限，需软解兜底。 |
| **Linux（桌面 & 云端无头）**<br>`VA-API` / `NVDEC & NVENC` / `Vulkan Video` | H.264、HEVC (8/10-bit)、VP9、AV1（依赖 GPU 代次与驱动，容器需透传 `/dev/dri` 或 NVIDIA runtime） | H.264、HEVC (8/10-bit)、AV1（新卡） | `DMA-BUF` → `VK_EXT_external_memory_dma_buf` 零拷贝；**无 GPU 的云端无头容器必须全靠软解软编兜底**。 |

- **全端硬件稳妥交集**：解码与编码均为 **H.264 / HEVC（8/10-bit）**。
- **必须保留软解兜底**：**AV1 / VP9**（老机型、鸿蒙、无头 Linux）、**ProRes / MJPEG / MPEG-2/4 / VVC**（非 Apple 平台）。

**3. 视频软解/软编许可证与专利合规矩阵（按当前临时 AGPLv3 + 商业双许可评估）**

视频合规必须同时审视 **代码许可证** 与 **标准专利池（MPEG LA / Via LA / Access Advance vs 免专利 AOM/WebM）**：

| 方向 | 格式 | 推荐软库 | 代码协议 | 专利风险与商业闭源可用性 |
| --- | --- | --- | --- | --- |
| **解码** | **AV1** | **`libdav1d`**（VideoLAN，FFmpeg 原生集成） | **BSD-2-Clause** | ✅ **免专利费、静态链接零障碍**；汇编级优化，4K 60fps 轻松软解，黄金标准。 |
| **解码** | **VP8 / VP9** | **`libvpx`** 或 FFmpeg 原生 `vp8`/`vp9` | **BSD-3** / **LGPL v2.1+** | ✅ **免专利费**，商业闭源友好。 |
| **解码** | **H.264 / AVC** | 动态链接 **LGPL FFmpeg**（全 Profile）；或 **OpenH264**（BSD-2，仅 Baseline/Main 8-bit，**缺 High/10-bit**） | **LGPL v2.1+** / **BSD-2** | ⚠️ **有专利池**（Cisco 仅对下载其预编译 OpenH264 二进制代付专利费，自编不免）；**优先走 OS 硬解由设备厂商承担专利授权**，桌面/Linux 通过动态链接 LGPL FFmpeg 兜底。 |
| **解码** | **H.265 / HEVC** | 动态链接 **LGPL FFmpeg**（内置 `hevc`）或 `libde265`（LGPL v3） | **LGPL v2.1+** | ⚠️ **多重复杂专利池**；商业闭源强烈优先 **OS 硬解**，软解仅作动态链接 LGPL 兜底。 |
| **解码** | **ProRes / MJPEG / MPEG-2/4** | 动态链接 **LGPL FFmpeg**（全部 LGPL 内置） | **LGPL v2.1+** | MPEG-2/4 专利已基本过期；ProRes 为 LGPL 逆向解码实现，开白名单即可零依赖通吃。 |
| **解码** | **H.266 / VVC** | FFmpeg 7.0+ 原生 `vvc`（LGPL）或 `VVdeC`（BSD-3） | **LGPL v2.1+** / **BSD-3** | ⚠️ 专利池早期且复杂；随通用 LGPL FFmpeg 顺带兼容，不主动推广。 |
| **编码** | **H.264** | 开源版：**`libx264`**（GPL v2）<br>商业无硬编兜底：**`OpenH264`**（BSD-2，画质/码控弱于 x264） | **GPL v2** / **BSD-2** | ❌ **`libx264` 商业闭源不可免费使用**！商业闭源必须优先 **OS 硬编**（VT / MF / NVENC / MediaCodec / OHOS）。 |
| **编码** | **H.265 / HEVC** | 开源版：**`libx265`**（GPL v2）<br>商业闭源：**无理想 BSD 替代品**（`kvazaar` BSD-3 生态与成熟度有限且仍有 HEVC 专利） | **GPL v2** | ❌ **`libx265` 商业闭源不可免费使用**！商业闭源 HEVC 编码强烈绑定 **OS 硬编**。 |
| **编码** | **AV1** | **`SVT-AV1`**（Intel/AOM） | **BSD-3-Clause Clear** | ✅ **商业闭源 100% 免费合法 + 免专利费！** 速度与画质俱佳，是**无头 Linux / 云端商业 SaaS 无 GPU 导出唯一零法务负担的现代编码器**。 |
| **编码** | **VP9** | **`libvpx`** | **BSD-3-Clause** | ✅ **免专利费**，适合 WebM 与带 Alpha 透明视频软编（速度慢于 SVT-AV1）。 |
| **编码** | **ProRes** | macOS 走 VideoToolbox 原生；跨平台 FFmpeg `prores_ks`（LGPL） | 系统 API / **LGPL v2.1+** | 非官方认证编码不可打 Apple ProRes 商标徽标，内部剪辑/中间文件可用。 |
| **编码** | **H.266 / VVC** | `VVenC`（BSD-3） | **BSD-3** | ⚠️ 编码极慢 + 专利复杂，**当前不必支持**。 |

**4. 推荐的视频编解码分层落地策略**
1. **解码层**：桌面/移动端优先 **OS 硬解零拷贝**（Apple VT 补 10-bit/AV1 → Windows `Vulkan Video`/`D3D11VA` 避开付费 HEVC MFT → Android/OHOS/Linux VA-API）；通用兜底走**动态链接 LGPL FFmpeg**（解除白名单通吃 AV1/VP9/ProRes/MJPEG/VVC）；若未来移动端商业版需去 LGPL，H.264/HEVC 全靠 OS 硬解 + 静态链接 **`libdav1d`（BSD-2）** 补齐 AV1。
2. **编码层（紧扣 `ISSUE-22`）**：优先经 `BackendRegistry` 接入 **各平台硬件编码器**（一次性解决 4K 性能、`libx264/x265` GPL 依赖、以及 H.264/HEVC 专利合规三座大山）；软编兜底按许可分流——**AGPLv3 开源构建**保留 `libx264`/`libx265` 并新增 **`SVT-AV1`**，**商业闭源无 GPU 构建**以 **`SVT-AV1`（BSD + 免专利）** 为主力、`OpenH264`（BSD）作 H.264 兼容兜底。

---

### 3. 色彩科学、HDR 与先进视频格式专项评估

#### 3.1 当前色彩管线能力盘点

| 能力项 | 当前状态 | 源码实况 | 评估与优先级 |
| --- | --- | --- | --- |
| YUV↔RGB 矩阵（BT.601 / BT.709 / BT.2020 NCL × Limited/Full） | ✅ 已支持（全链路统一 SSOT） | [`color_math.hpp`](../src/yacut/core/color_math.hpp) 完整；软编/硬编与 GPU 回读统一复用 `rgb_to_yuv_fixed_q8` / `rgb_to_yuv_coeffs`（含 BT.2020 NCL） | 已有 |
| 原色色域线性转换（BT.601 / BT.709 / Display P3 / BT.2020 / ACES AP0·AP1 / 相机广色域） | ✅ 已支持 | 含 **Bradford CAT（D65↔D60）** 的 CIE xy 精确 3×3 矩阵，Metal / Vulkan / CPU 共享 | 已有 |
| 传递函数（Linear / sRGB / BT.709 SDR） | ✅ 已支持 | 精确区分 sRGB 与 BT.709；✅ 全部 3 个图片解码器（WIC / ImageIO / FFmpeg）已修正为 `TransferFunction::srgb` | 已有 |
| 线性预乘 Alpha 工作空间（`RGBA16F`）+ TPDF 抖动 | ✅ 已支持（桌面 GPU） | CPU 兜底支持 10-bit 高精度浮点转 SDR `BGRA8` | 已有 |
| 显示器色彩管理（Windows ICC 33³ 3D LUT / EDID / Win11 ACM 检测） | ✅ 已支持（Windows） | [`win32_display_color.cpp`](../src/yacut/platform/windows/win32_display_color.cpp) 非常完善；macOS 交由 CoreAnimation/Metal `colorspace` | 已有 |
| **PQ (ST 2084) / HLG (ARIB STD-B67 + BT.2100 OOTF) EOTF 与 BT.2390 HDR→SDR Tone Mapping** | ✅ 已支持（解码→SDR 合成全通） | [`color_math.hpp`](../src/yacut/core/color_math.hpp)、Vulkan GLSL、Metal MSL 与 CPU 共享同一套数学 SSOT：BT.2408 203 nits 白基准 + 结合 `MaxCLL`/`MasteringMaxLuminance` 的 MaxRGB BT.2390 EETF + BT.2020→BT.709 亮度保持软色域裁剪 | 已有（解码链路） |
| **10-bit 纹理上传与采样（`P010` / `YUV*10LE` / `YUVA*10LE`）** | ✅ 已支持 | Vulkan（`R16_UNORM`/`R16G16_UNORM`）、Metal（`R16Unorm`/`RG16Unorm` 含 10-bit `CVPixelBuffer` 零拷贝）与 CPU 兜底全面支持，复用同一套 2/3/4-plane Shader（`sample_scale` 区分 MSB/LSB） | 已有 |
| **HDR 完整编辑与导出（HDR10 / HLG 10-bit 输出 + 元数据透传）** | ✅ 已支持 | `EditorConfig::WorkingColorSpace::bt2020_hdr` 线性直通工作空间 + Metal/Vulkan 10-bit `P010`（PQ/HLG）GPU 回读 + Apple IOSurface 零拷贝直通编码 + `Muxer` 写回 `mdcv`/`clli`（macOS arm64 实机全链路验收） | 已有 |
| **HDR 监视器直通预览（Win/Linux Vulkan HDR10·scRGB SwapChain / macOS Metal EDR）** | ✅ 已支持 | 共享决策与格式协商 SSOT [`hdr_display_policy.hpp`](../src/yacut/core/hdr_display_policy.hpp)；macOS [`cocoa_window.mm`](../src/yacut/platform/macos/cocoa_window.mm) 支持 `CAMetalLayer` `RGBA16Float` + `wantsExtendedDynamicRangeContent` + `ExtendedLinearITUR_2020`/`DisplayP3`/`SRGB`；Vulkan [`vulkan_swapchain.cpp`](../src/yacut/platform/vulkan/vulkan_swapchain.cpp) + [`present.frag`](../src/yacut/platform/vulkan/shaders/present.frag) 支持 `A2B10G10R10_UNORM + HDR10_ST2084_EXT`（含 `VK_EXT_hdr_metadata`）与 `R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR_EXT`（scRGB），SDR 屏自动 BT.2390 软滚降 | 已有（Vulkan 已在 Win RTX 3060 Ti 通过单测/压测，仅待物理 HDR 显示器点亮回归） |
| **ACES 2.0（`WorkingColorSpace::aces_cg`）、外部 `.ocio` / `.cube` 3D LUT 与相机 Log（OpenColorIO v2）** | ✅ 已支持（桌面端 OCIO v2；移动端轻量内置） | [`cube_lut.cpp`](../src/yacut/core/cube_lut.cpp) + [`color_management.cpp`](../src/yacut/core/color_management.cpp) + [`ocio_color_backend.cpp`](../src/yacut/core/ocio_color_backend.cpp)（桌面端 OpenColorIO v2.5 BSD-3，支持内置 ACES 2.0 Studio/CG 配置、外部 `.ocio`、Look 与 `.cube` 串联、主流相机 Log IDT/ODT，以 **ACEScct Log Shaper + 65³ float 3D LUT** 接入 Vulkan/Metal/CPU；移动端自动跳过 OCIO 走轻量 Bradford CAT + `.cube`） | 已有（移动端精简 Log/ODT 按需扩展） |

#### 3.2 先进格式专项深度评估（H.265 / AV1 / H.266 / HDR / HLG / Dolby Vision）

| 先进标准 | 行业现状与用户接触频率 | 在 YACut.CLI 中的技术现实与建议策略 | 结论与优先级 |
| --- | --- | --- | --- |
| **H.265 / HEVC（含 10-bit）** | **极高**。几乎所有 iPhone、高端安卓、无人机（大疆）、运动相机（GoPro/Insta360）的默认格式，10-bit 占比极高。 | 8-bit 与 10-bit Main10 解码（软解 + D3D11VA + VT `x420` + GPU `R16_UNORM` 上传）及 10-bit 导出与硬编均已落地。 | **✅ 已落地（解/编全通）** |
| **AV1** | **高且快速上升**。YouTube/B站/Netflix/Chrome 主力分发编码，RTX 40 / Apple M3+ / 新安卓芯片均已内置硬解。 | 软解走 FFmpeg 内置 `libdav1d`（4K 60fps 轻松软解），配合非 NALU 包路径与硬解探测全平台支持解码；导出侧已接入 `libsvtav1` 与硬件编码。 | **✅ 已落地（解/编全通）** |
| **H.266 / VVC** | **极低（早期）**。2026 年消费级拍摄设备几乎无普及，浏览器/手机/主流剪辑软件（Premiere/剪映/FCP）支持极少，硬解芯片仅极少数 SoC 支持，编码耗时长 5–10×。 | **解码**：已随通用 FFmpeg 软解顺带放开 FFmpeg 7.0+ 原生 `vvc` 观察性软解。<br>**编码/硬解**：投入产出比极低，**不必专门投入**。 | **✅ 软解已顺带兼容，编码不必支持** |
| **HLG（ARIB STD-B67）** | **极高**。**iPhone 12–17 默认开启的“HDR 视频”正是 HLG（HEVC 10-bit + Dolby Vision Profile 8.4）**，广播电视/微单（索尼/佳能）也广泛使用。 | 已按标准实现 HLG 逆 OETF + OOTF → 线性 BT.2020 → BT.2390 色调映射 + 色域映射至 SDR BT.709，并已补齐 `bt2020_hdr` 线性工作空间与原生 HLG 10-bit 导出/HDR 直通预览。 | **✅ 已落地（映射与原生导出全通）** |
| **HDR10（PQ / ST 2084 + 静态元数据）** | **高**。安卓旗舰手机（三星/小米/OPPO 等 HDR10/HDR10+）、游戏录屏（Windows HDR 录屏）、电影片源、YouTube HDR 的标准。 | 已实现 PQ EOTF（ST 2084，结合流级 `MaxCLL`/`MasteringMaxLuminance` 做内容自适应 BT.2390 色调映射，缺失时按 1000 nits 兜底），并已补齐 PQ 10-bit 导出、`mdcv`/`clli` 写盘与 HDR10 直通预览。 | **✅ 已落地（映射与原生导出全通）** |
| **HDR10+（ST 2094-40 动态元数据）** | **中低**。向下完全兼容 HDR10 基底层。 | 消费端按 HDR10 基底层做色调映射已能得到高画质；解析逐帧动态 JSON/SEI 增益有限。 | **按 HDR10 兼容即可，动态元数据暂不必支持（P3）** |
| **Dolby Vision（杜比视界）** | **呈现两极分化**：<br>• **Profile 8.4（iPhone 拍摄）**：基底层就是标准 10-bit HLG。<br>• **Profile 8.1（主流蓝光/部分手机）**：基底层是标准 10-bit HDR10 PQ。<br>• **Profile 5（Apple TV+/Netflix/流媒体）**：专有 IPTPQc2 色彩空间，**无兼容基底层**（直接按 YUV 解会全屏紫绿）。 | **分级策略（已落地）**：<br>1. **Profile 8.4 / 8.1（导入编辑）**：已通过 10-bit HLG / PQ 基底层无缝正确导入与剪辑，覆盖绝大多数用户实拍杜比视界素材。<br>2. **Profile 5（导入）**：已显式拦截并返回可诊断错误码而非紫绿花屏；短期不引入 `libdovi` RPU 解码。<br>3. **Dolby Vision 编码导出**：需要 Dolby 官方商业授权与闭源 SDK，**不必支持原生杜比视界封装认证**（导出标准 10-bit HLG 或 HDR10 即可在所有 HDR 屏正常点亮）。 | **✅ 8.4/8.1 与 Profile 5 拦截已落地**<br>**Profile 5 解码 P3；DV 认证编码不必支持** |

---

### 4. 图片与图形（Images & Graphics）

| 类别 | 格式/特性 | 当前状态 | 代码依据与细节 | 应支持？ | 优先级 |
| --- | --- | --- | --- | --- | --- |
| **静态图解码** | PNG（含 Alpha）、JPEG、BMP、TIFF | ✅ 已支持 | WIC / ImageIO / FFmpeg 三层落地，支持 EXIF 方向、降采样与精确 `TransferFunction::srgb` 标注 | 核心 | 已有 |
| **静态图解码** | WebP（静态） | ✅ 已支持 | macOS ImageIO + FFmpeg 软解兜底（Windows WIC 需扩展，失败自动回落 FFmpeg） | 已有 | 已有 |
| **静态图解码** | **HEIC / HEIF & AVIF** | ✅ 已支持（跨平台加固） | macOS ImageIO 原生支持；[`soft_image_decoder.cpp`](../src/yacut/ffmpeg/soft_image_decoder.cpp) 补齐多流主图挑选（跳过缩略图/辅助流）与 10-bit `YUV*10LE`/`YUVA*10LE`/`GBRP10LE` + PQ/HLG/CICP 转换，Windows 无商店扩展与无头 Linux 均可稳定解码 | 核心 | 已有 |
| **静态图解码** | **图片内嵌 ICC Profile（Display P3 / AdobeRGB）** | ✅ 已支持（全平台含无头） | Windows WIC ✅、macOS ImageIO ✅、无头/软解路径经纯 C++20 零依赖 [`icc_profile.cpp`](../src/yacut/core/icc_profile.cpp) 解析 ICC v2/v4 Matrix-Shaper RGB（`XYZ`/`curv`/`para` 0–4 + Bradford D50→D65）精确转 sRGB | 核心 | 已有 |
| **动图解码** | **GIF / APNG / Animated WebP（多帧动画）** | ✅ 已支持（全多帧时间轴播放） | GIF 与 APNG 经 FFmpeg 视频管线多帧解码与 Seek；Animated WebP 由自研纯 C++ RIFF `ANIM`/`ANMF` 画布合成器 [`animated_webp.cpp`](../src/yacut/ffmpeg/animated_webp.cpp) 驱动 `AV_CODEC_ID_WEBP` 无缝接入 `MediaStreamReader` / `SoftVideoDecoder`（含 Alpha 混合/背景清除与 Seek） | 核心 | 已有 |
| **静态图编码** | PNG / JPEG / BMP / 原始 YUV420P | ✅ 已支持 | [`soft_image_encoder.cpp`](../src/yacut/ffmpeg/soft_image_encoder.cpp) + WIC + ImageIO | 核心 | 已有 |
| **静态图编码** | **WebP 编码**（抽帧 / Contact Sheet 省 Token 体积） | ✅ 已支持 | `ImageEncodeFormat::webp` 已贯通 [`soft_image_encoder.cpp`](../src/yacut/ffmpeg/soft_image_encoder.cpp)（优先 FFmpeg `libwebp` 有损+Alpha/无损，无 `libwebp` 自动回落内置纯 C++ RFC 9649 无损 `VP8L`）与 `YACutGrabber`/`MediaGrabber`（单帧/批量/Contact Sheet `.webp`） | **应支持** | 已有 |
| **矢量与排版** | **文字与字幕（SRT / ASS / 样式文本、CJK、描边/阴影/背景框）** | ⏳ 待补 | 当前无文字引擎、无字幕解析 | **必须支持**（口播/短视频剪辑核心刚需，HarfBuzz + FreeType / Skia / 平台文本） | **P1** |
| **矢量与排版** | **SVG 矢量图形** | ✅ 已支持 | 已通过 MIT 源码引入 **ThorVG v1.0.0**（`third_party/thorvg`），落地 [`svg_image_decoder.cpp`](../src/yacut/pipeline/svg_image_decoder.cpp)（`hal::IImageDecoder`，按目标画布自适应光栅化 + sRGB Straight BGRA8，支持 `probe_media` / 预览 / 抽帧 / 导出） | **P2** | 已有 |
| **矢量与排版** | **Lottie 动效矢量** | ✅ 已支持 | 已通过 MIT 源码引入 **ThorVG v1.0.0**（`third_party/thorvg`），落地 [`lottie_decoder.cpp`](../src/yacut/pipeline/lottie_decoder.cpp)（`probe_lottie_file` / `LottieAnimationDecoder` / `LottieImageDecoder`），无缝贯通 `probe_media` / 预览 / Seek / 变速 / 倒放 / 抽帧 / 多轨透明导出 | 已有 | 已有 |
| **图形合成** | 4×4 仿射变换、透明度、`source_over`/`add`/`multiply`、`dissolve` | ✅ 已支持 | Metal / Vulkan / CPU 全通 | 已有 | 已有 |
| **图形合成** | **Crop（裁剪）、单片段 `.yafx` 滤镜管线（`EffectOp`）** | ✅ 已支持 | Crop 与旋转/锚点/透明度全端（CPU/Metal/Vulkan）落地；`EffectOp` 已复用 `execute_yafx_package()` 接入 `clip.effects[]` | 核心 | 已有 |
| **图形合成** | **片段级 Flip（`flip_x`/`flip_y`）、扩展混合模式（`screen`/`overlay`/`soft_light` + L1 `blend_mode`）** | ✅ 已支持 | Vulkan / Metal / CPU 全端落地（`screen` 走固定功能管线、`overlay`/`soft_light` 走懒分配乒乓 Shader，线性工作空间采用感知对齐 Linear→sRGB→Blend→Linear） | 核心 | 已有 |
| **图形合成** | **蒙版（`MaskApplyOp`）、调节层（`adjustment`）** | ⏳ 待补 | `MaskApplyOp` 当前透传占位 | **必须支持**（Mask / 调节层 P1） | **P1** |
| **专业/HDR 图像** | Ultra HDR JPEG（Gain Map）、OpenEXR（`.exr`）、PSD 分层、相机 RAW（DNG/CR3/ARW） | ❌ 不支持 | Gain Map 仅作普通 SDR JPEG 读取已可用；EXR/RAW/PSD 分层属影视 VFX 与修图软件范畴 | **不必支持**（Gain Map 未来做完整 HDR 时再议） | **不做/P3** |

---

### 5. 音频（Audio）

| 类别 | 格式/特性 | 当前状态 | 代码依据与细节 | 应支持？ | 优先级 |
| --- | --- | --- | --- | --- | --- |
| **音频解码** | AAC / MP3 | ✅ 已支持 | 经 `hal::IAudioDecoder` 优先走 Windows Media Foundation / Apple AudioToolbox 原生解码，自动回落通用 [`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp) | 核心 | 已有 |
| **音频解码** | **PCM / WAV（u8/s16/s24/s32/f32/alaw/ulaw）、FLAC、Opus、Vorbis、ALAC** | ✅ 已支持 | Windows MF / Apple AudioToolbox 零开销直通 PCM 并支持原生 FLAC/ALAC/Opus 等；通用 [`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp) 已解除白名单、完整透传流参数并内置 `SwrContext` 自动转 `FLTP` 与 EOS 排空 | 核心 | 已有 |
| **音频解码** | **AC-3 / E-AC-3（Dolby Digital / Plus）、DTS、WMA、AMR** | ✅ 已支持 | AC-3/E-AC-3/WMA 在系统支持时优先走 Windows MF / Apple AudioToolbox 原生解码，其余及 DTS/AMR 自动回落动态链接 LGPL FFmpeg 软解，完整保留声道布局或按 BS.775 下混 | 核心 | 已有 |
| **音频编码** | AAC-LC + WAV（s16le / f32le，含多声道） | ✅ 已支持 | AAC-LC 优先 Windows MF / Apple AudioToolbox 原生编码（含 ASC 提取），回落 FFmpeg 软编；WAV 支持 1–2ch 标准 44B RIFF 与 >2ch/自定义布局 68B `WAVEFORMATEXTENSIBLE` | 核心 | 已有 |
| **音频编码** | **FLAC / Opus / ALAC / MP3 编码 & MOV/MP4/MKV/WebM 内封** | ✅ 已支持 | `hal::IAudioEncoder` + Windows MF（AAC/FLAC + Opus/ALAC 探测）+ Apple AudioToolbox（AAC/FLAC/ALAC/Opus）+ [`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp)（`libmp3lame` / `libopus` 优先）+ `YACutExporter` `AudioExportCodec` 已全面接入 | 核心 | 已有 |
| **声道与采样** | 任意采样率重采样、Mono ↔ Stereo、`skip_samples` / priming 裁切、防漂移补静音 | ✅ 已支持 | `SampleConverter` + `AudioTrackDecoder`（[`audio_pipeline.cpp`](../src/yacut/editor/audio_pipeline.cpp)） | 已有 | 已有 |
| **声道与采样** | **精确声道布局保留与正确 5.1/7.1 Downmix** | ✅ 已支持 | [`audio_layout.hpp`](../src/yacut/core/audio_layout.hpp)（`core::ChannelLayout` + SMPTE/WAVE 位掩码预设）全链路透传；[`sample_converter.cpp`](../src/yacut/ffmpeg/sample_converter.cpp) 采用 `av_channel_layout_from_mask` + 归一化 ITU-R BS.775 下混；已修复 [`wasapi_audio_output.cpp`](../src/yacut/platform/windows/wasapi_audio_output.cpp) `dwChannelMask` 与 [`coreaudio_output.cpp`](../src/yacut/platform/macos/coreaudio_output.cpp) `kAudioQueueProperty_ChannelLayout`；`probe_media` 透出 `channel_layout` | 核心 | 已有 |
| **空间音频** | **Dolby Atmos（E-AC-3 JOC / TrueHD）/ DTS:X / Ambisonics** | ❌ 不支持 | 需专有对象渲染器与 Dolby 授权；作为导入素材已可按 E-AC-3 5.1 基底层正常读取并按 BS.775 下混 | **对象级空间音频不必支持**（E-AC-3 5.1 基底层已可正常读） | **不做** |
| **音频 DSP** | 多轨混音、音量/静音、线性淡入淡出、倒放、变调变速、**软限幅防爆音（Soft Limiter）** | ✅ 已支持 | [`audio_mixer.cpp`](../src/yacut/core/runtime/audio_mixer.cpp) 已将裸硬削波升级为 C1 平滑软膝限幅（`|x| <= 0.95` 线性、`> 0.95` 经 `tanh` 平滑饱和至 `[-1.0, 1.0]`） | 核心 | 已有 |
| **音频 DSP** | **响度测量/归一化（ITU-R BS.1770-4 LUFS + 4× True Peak Limiter）与静音/波形分析** | ✅ 已支持 | 零依赖纯 C++20 `LoudnessMeter` + `TruePeakLimiter`（[`loudness.cpp`](../src/yacut/core/dsp/loudness.cpp)），支持 `AudioMixer` 可选砖墙限幅与 `YACutExporter` 两遍响度归一化（WAV/复用封装，`-14/-16/-23 LUFS` + `-1.0 dBTP`）；静音检测与波形包络分析已落地 [`media_audio_analyze.{hpp,cpp}`](../src/yacut/editor/media_audio_analyze.cpp) 并接入 `yacut audio analyze` CLI | **必须支持** | 已有 |
| **音频 DSP** | **变速不变调（Time-Stretch / Pitch Preservation）** | ✅ 已支持 | MIT 头文件库 **Signalsmith Stretch + Signalsmith Linear** `TimeStretcher`（[`time_stretcher.cpp`](../src/yacut/core/dsp/time_stretcher.cpp)，`0.1x–8.0x` 保音高变速、`> 8.0x` 自动静音、实时 `presetCheaper` / 导出 `presetDefault`）+ `clip.preserve_pitch`（默认 `true`，正倒放/预览/导出全通） | **必须支持** | 已有 |
| **音频 DSP** | 自动闪避（Ducking）、等功率交叉淡化、基础 EQ / 压缩 / 降噪钩子 | ⏳ 待补 | 短视频/口播高阶质量项 | **应支持** | **P2** |
| **音频输出后端** | Windows WASAPI / macOS AudioQueue / Linux ALSA·PipeWire / iOS AudioQueue / Android AAudio | ✅ 桌面/Linux/iOS/Android 已支持（OHOS 待补） | Windows WASAPI、macOS CoreAudio AudioQueue（含多声道布局）、Linux [`alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp)（`libasound.so.2` 动态加载，透明兼容 PipeWire/PulseAudio/嵌入式 ALSA）、iOS [`ios_audio_output.mm`](../src/yacut/platform/ios/ios_audio_output.mm) 与 Android [`aaudio_audio_output.cpp`](../src/yacut/platform/android/aaudio_audio_output.cpp)（API 26+ `AAudio` 低延迟 Float32 + 断连自愈）均已落地；OHOS（`OHAudio`）随鸿蒙平台补齐 | 已有（除 OHOS 外）；OHOS 随平台补齐 | 桌面/Linux/iOS/Android 已有，OHOS **P2** |

#### 5.2 音频硬/软架构、各平台原生编解码集合与许可证合规回落方案

**1. 现状：软硬件分工（已落地 HAL 原生优先 + 软解/软编自动回落）**
- **编解码 HAL（[`audio_decoder.hpp`](../src/yacut/hal/audio_decoder.hpp) / [`audio_encoder.hpp`](../src/yacut/hal/audio_encoder.hpp)）**：已引入 `hal::IAudioDecoder`、`hal::IAudioEncoder` 与 `BackendKind::{audio_decoder, audio_encoder}`；`AudioPipeline`、`YACutExporter` 与 `extract_audio` 统一经 `BackendRegistry` 优先选用平台原生编解码器，不支持时自动无缝回落动态链接 LGPL FFmpeg：
  - **Windows 原生后端（零第三方依赖，仅动态链接系统 `mfplat` / `mfuuid`）**：[`mf_audio_decoder.cpp`](../src/yacut/platform/windows/mf_audio_decoder.cpp)（`"windows_mf_audio_decoder"`，经 `MFTEnumEx` 动态探测 AAC/MP3/FLAC/ALAC/Opus/AC-3/E-AC-3/WMA + 零开销直通 PCM，读取 `MF_MT_AUDIO_CHANNEL_MASK`）与 [`mf_audio_encoder.cpp`](../src/yacut/platform/windows/mf_audio_encoder.cpp)（`"windows_mf_audio_encoder"`，支持 AAC-LC 含 ASC 提取与 FLAC）。**已在真实 Windows 宿主（`build/host` 与 `build/preview`）通过全量单测与烟测验证。**
  - **Apple / macOS 原生后端（仅链接系统 `AudioToolbox` / `CoreAudio` Framework）**：[`audiotoolbox_audio_decoder.cpp`](../src/yacut/platform/apple/audiotoolbox_audio_decoder.cpp)（`"apple_audiotoolbox_audio_decoder"`，支持 AAC/MP3/FLAC/ALAC/Opus/AC-3/E-AC-3 + 直通 PCM）、[`audiotoolbox_audio_encoder.cpp`](../src/yacut/platform/apple/audiotoolbox_audio_encoder.cpp)（`"apple_audiotoolbox_audio_encoder"`，支持 Apple AAC-LC/FLAC/ALAC/Opus）及 [`apple_audio_layout.hpp`](../src/yacut/platform/apple/apple_audio_layout.hpp)（`ChannelLayout` ↔ CoreAudio 布局与 ISO 14496-1 `esds` ASC 编解码）。**已在真实 macOS arm64 宿主通过全量单测与压测验证。**
  - **通用软件兜底与重采样/混音**：平台原生不支持或未注册的格式（如 Vorbis、DTS、AMR、Linux 无头环境或 Windows 缺扩展 SKU）自动回落动态链接 LGPL FFmpeg（[`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp) / [`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp)）；重采样与归一化 ITU-R BS.775 下混由 `libswresample` 承接，多轨混音与软限幅在 CPU 执行（详见 [`platform_acceleration.md`](platform_acceleration.md#L80-L92)：保障多轨非线性拼接、变速/倒放与预览导出一致性）。
- **播放输出（Sink）：平台原生低延迟硬件回调**（Windows WASAPI 已修复多声道 `dwChannelMask`、macOS CoreAudio AudioQueue 已注入 `kAudioQueueProperty_ChannelLayout`）。

**2. 各平台原生音频编解码 API 支持集合**
> 接入 OS 原生音频编解码 API 的核心价值在于：**减小移动端包体、借助操作系统解决受专利保护格式（AAC / AC-3 / E-AC-3）的合规风险、以及获得更佳的 AAC 编码音质**（尤其是 Apple AAC）。

| 平台与原生 API | 原生**解码**支持集合 | 原生**编码**支持集合 | 主要缺口与注意点 |
| --- | --- | --- | --- |
| **macOS / iOS**<br>`AudioToolbox` (`AudioConverter`) | AAC (LC/HE/HEv2/xHE)、MP3、PCM、ALAC、FLAC、Opus、**AC-3 / E-AC-3**、AMR、G.711 | **AAC (LC/HE，业界顶级音质)**、ALAC、FLAC、PCM、Opus（新系统） | 无 Vorbis（OGG）、无 DTS/WMA；无 MP3 编码 |
| **Windows**<br>`Media Foundation` (MFT) | AAC (LC/HE)、MP3、PCM、WMA、FLAC、ALAC；Opus/Vorbis（依赖 Web Media Extensions） | AAC-LC、FLAC、ALAC、WMA、PCM、MP3（部分 SKU 受限） | **Win11 24H2 起移除内置 AC-3 解码**；Server/LTSC 常缺 Opus/Vorbis；无 Opus/Vorbis 编码 |
| **Android**<br>NDK `AMediaCodec` | **CDD 强制**：AAC (全系)、MP3、PCM、FLAC、Opus、Vorbis、AMR；**厂商可选**：AC-3/E-AC-3、ALAC | AAC (LC/HE/ELD)、FLAC、Opus (API 29+)、AMR | ALAC / AC-3 / E-AC-3 机型碎片化；无 MP3/Vorbis 编码 |
| **鸿蒙 NEXT / OHOS**<br>`AVCodec Kit` (`OH_AudioCodec`) | AAC (LC/HE/HEv2)、MP3、PCM、FLAC、Vorbis、Opus、AMR、G.711（AC-3 视设备授权） | AAC-LC、FLAC、Opus、AMR、G.711 | ALAC / DTS / AC-3 依赖设备能力，不可强假设 |
| **Linux**<br>（无头 CLI / 服务器） | 无统一 OS 原生编解码 API | 无统一 OS 原生编解码 API | PipeWire/ALSA 只管设备 IO，必须走软解/软编 |

- **四端原生稳妥交集**：解码为 `AAC` / `MP3` / `PCM` / `FLAC`；编码为 `AAC-LC` / `FLAC` / `PCM`。
- **必须有软解兜底的格式**：`Opus`、`Vorbis`、`ALAC`、`AC-3 / E-AC-3`、`DTS`，以及全部 Linux 场景。

**3. 许可证兼容的软解/软编方案（按当前临时 AGPLv3 + 商业双许可评估）**

结合 [`src/yacut/ffmpeg/CMakeLists.txt`](../src/yacut/ffmpeg/CMakeLists.txt#L4)（仅动态链接 LGPL，禁 GPL 组件）与 [`LICENSE-COMMERCIAL.md`](../LICENSE-COMMERCIAL.md)，有两套互补方案：

- **方案 A：动态链接 LGPL 裁剪版 FFmpeg（桌面 & Linux CLI 主力）**
  - 关闭 `--enable-gpl` 与 `--enable-nonfree` 后的 FFmpeg 为 **LGPL v2.1+**，桌面与 Linux 商业闭源动态链接完全合法。
  - 原生内置解码：`aac`、`mp3`、`pcm_*`、`flac`、`alac`、`opus`、`vorbis`、`ac3`、`eac3`、`dca`（DTS）、`wmav1/v2`、`amr`、`ape`、`wavpack` 等；编码：`aac`、`flac`、`alac`、`pcm_*`，外挂 BSD `libopus` / `libvorbis` 不破坏 LGPL。
  - **禁用项**：`libfdk-aac`（非自由许可，与 AGPLv3/GPL 不兼容）、`liba52`/`libdca`（GPL）。
  - **局限**：iOS / 鸿蒙商业闭源静态链接 LGPL 合规成本高，需动态 Framework 或切换至「OS 原生 + 方案 B」。

- **方案 B：全 Permissive（MIT / BSD / Apache-2.0 / Public Domain）轻量纯软回落栈（可静态链接、零 LGPL 传染、总增量 < 500 KB）**

| 能力/格式 | 推荐库 | 代码协议 | 专利状态 | 说明 |
| --- | --- | --- | --- | --- |
| **WAV / PCM** | `dr_wav`（或自写） | MIT-0 / Public Domain | 免专利 | 单头文件，支持 s8/16/24/32、f32、RF64 |
| **FLAC** | `dr_flac`（解）/ `libFLAC`（编+解） | MIT-0 / BSD-3 | 免专利 | `dr_flac` 极轻；`libFLAC` 官方参考库 |
| **MP3 解码** | `minimp3` 或 `dr_mp3` | CC0 / MIT-0 | **已过期（2017）** | 单头文件 + SIMD，商业闭源无专利风险 |
| **Opus 编/解** | `libopus`（Xiph 官方） | BSD-3-Clause | 免专利 | 编解码黄金标准 |
| **Vorbis 解/编** | `stb_vorbis`（解）/ `libvorbis`（编+解） | MIT / BSD-3 | 免专利 | 补齐 Apple / Win 的 OGG 缺口 |
| **ALAC 编/解** | Apple 开源 `alac` | Apache-2.0 | 免专利 | 补齐 Android / Linux 缺口 |
| **重采样** | `libsamplerate` 或 `SpeexDSP` | BSD-2 / BSD-3 | 免专利 | 无 FFmpeg 裁剪版下可替代 `libswresample` |
| **变速不变调** | `Signalsmith Stretch` | **MIT** | 免专利 | 现代 C++，音质优于传统 WSOLA/SoundTouch（LGPL） |
| **AAC / AC-3 / E-AC-3** | 无理想免专利 Permissive 软库 | — | **有专利池** | 商业闭源下**优先走 OS 原生 API**（或用户侧动态链接 LGPL FFmpeg） |

- **推荐分层落地与进展**：
  1. **✅ 已落地（桌面 Windows / macOS + 无头 CLI 软兜底，`36c3775`..`0774f65`）**：已引入 `IAudioDecoder` / `IAudioEncoder` HAL 与 `core::ChannelLayout`，优先走 Windows Media Foundation / Apple AudioToolbox 原生编解码（零第三方依赖），平台缺口与无头环境自动回落动态链接 LGPL FFmpeg 通用软解/软编与 `SwrContext` BS.775 下混；
  2. **⏳ 后续演进（移动端音频编解码与无 FFmpeg 商业闭源裁剪）**：Linux 原生 ALSA 音频输出（[`alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp)）、iOS 原生音频栈（Apple AudioToolbox + [`ios_audio_output.mm`](../src/yacut/platform/ios/ios_audio_output.mm)）与 Android `AAudio` 音频输出（[`aaudio_audio_output.cpp`](../src/yacut/platform/android/aaudio_audio_output.cpp)）均已落地，后续按需补齐 Android（`AMediaCodec` 音频）/ 鸿蒙（`OH_AudioCodec` + `OHAudio`）原生后端；若未来移动端商业版需去 LGPL FFmpeg，再以「OS 原生 API + 上表 MIT/BSD 轻量纯软回落栈」替换软件兜底层。

---

## 三、总览：应支持 vs 不必支持 与 优先级汇总

### 🔴 P0 — 立刻补齐（夯实“真实素材不翻车”底线）
1. ~~**通用音频解码底座**~~ — **✅ 已完成（`36c3775`..`0774f65`）**：已引入 `hal::IAudioDecoder`/`IAudioEncoder` 与 `core::ChannelLayout`，落地 Windows Media Foundation / Apple AudioToolbox 原生编解码与 FFmpeg 通用软解（内置 `SwrContext` 转 `FLTP` + BS.775 下混），一次打通 **WAV/PCM、Opus、FLAC、Vorbis、ALAC、AC-3/E-AC-3、DTS、WMA、AMR**。
2. ~~**通用视频软解底座**~~ — **✅ 已完成**：废除 `soft_video_decoder` 的 H.264/HEVC 白名单，支持 `BitstreamFormat::raw_packet` 非 NALU 帧流直通（**AV1/`libdav1d`、VP9/VP8 含 WebM Alpha/`libvpx`、MJPEG、MPEG-4/2/1、WMV1-3/VC-1、动图 GIF、观察性 H.266/VVC**）；完成全量非 10-bit 像素格式（`YUVJ*` Full-Range、`YUV422P/444P`、`YUVA420P/422P/444P` 及 4-plane GPU Shader、零 `libswscale` 边缘 8-bit 归一化）；同步落地 Windows D3D11VA 硬解与 macOS VideoToolbox 多格式能力探测回落。
3. ~~**10-bit 像素管线 + HDR（HLG / PQ）→ SDR 基础色调映射 + ProRes**~~ — **✅ 已完成（解码→SDR 合成全通）**：
   - 完成 Windows D3D11VA 10-bit `P010`（HEVC Main10 / VP9 Profile 2 / AV1 10-bit）、Apple VideoToolbox 10-bit `P010`（`x420`/`xf20` 零拷贝 Metal + ProRes 422 探测）、FFmpeg 通用 10-bit/ProRes（422/4444 Alpha）软解及 12/16-bit 零 `libswscale` 纯 C++ 归一化；
   - Vulkan（`R16_UNORM`/`R16G16_UNORM`）、Metal（`R16Unorm`/`RG16Unorm`）与 CPU 兜底全面支持 7 种 10-bit 布局；
   - 在 `color_math.hpp`、Vulkan GLSL、Metal MSL 与 CPU 统一实现 **PQ（ST 2084）& HLG（ARIB STD-B67 + BT.2100 OOTF）EOTF + BT.2390 EETF HDR→SDR 色调映射 + BT.2020→BT.709 亮度保持色域裁剪**；放行 **Dolby Vision Profile 8.4/8.1** 走基底层，显式拦截 **Profile 5**。
4. **基础细节纠偏与防爆音**：
   - ✅ **已完成**：修正 WIC / ImageIO / FFmpeg 全部 3 个图片解码器将 sRGB 图片误标 `TransferFunction::sdr` 的问题（统一为 `TransferFunction::srgb`）；
   - ✅ **已完成（`0774f65`）**：音频混音器增加软限幅（Soft Limiter）替换裸 `clamp(-1, 1)` 硬削波；
   - ✅ **已完成**：视频基础构图（单片段 `LayerCrop` / `flip_x` / `flip_y` / `FillMode` 已在 CPU/Metal/Vulkan 全端落地）。

### 🟡 P1 — 重点建设（生产级 NLE & Agent 核心竞争力）
1. ~~**硬件编解码全面提速与零拷贝外部纹理直通**~~ — **✅ 已完成（桌面 + 嵌入式 Linux 全面落地）**：
   - ✅ **已完成**：`YACutExporter` 已接入 `BackendRegistry(BackendKind::encoder)` 实现硬件视频编码优先（Apple VideoToolbox H.264/HEVC 8&10-bit/ProRes/AV1 探测 + Windows NVENC/QSV·VP9/AMF/MF + Linux NVENC/VA-API·VP9/V4L2 M2M，对应 `ISSUE-22`）及 `YACUT_ALLOW_GPL_CODECS` 许可分流软编（`SVT-AV1`/`OpenH264`/`libvpx-vp9`/`prores_ks`）；
   - ✅ **已完成**：Windows D3D11VA 8/10-bit 硬解（含 MJPEG/MPEG-4 探测）、macOS VideoToolbox 10-bit `P010`（`x420` 零拷贝 Metal + ProRes/AV1/VP9 探测）与 Linux NVDEC/VA-API/V4L2 M2M 硬解均已落地；
   - ✅ **已完成**：Apple **`Metal → IOSurface CVPixelBuffer → VideoToolbox`** 导出零回读直通（NV12/P010/P210，macOS arm64 实机验收）、Windows **`D3D11VA ↔ Vulkan`**（`VK_KHR_external_memory_win32`）与 Linux **`VA-API DMA-BUF ↔ Vulkan`**（`VK_EXT_external_memory_dma_buf`）外部显存零拷贝导入（均支持不可用时自动无缝回落 CPU 拷贝；Win/Linux 待对应宿主机实机回归）。
2. ~~**完整 10-bit HDR 编辑与导出闭环**~~ — **✅ 已完成**：
   - ✅ **已完成**：`EditorConfig::WorkingColorSpace`（`bt709_sdr` / `display_p3` / `bt2020_hdr`）广色域/HDR 线性直通工作空间（保留 `>1.0` 线性 HDR 高光不做 BT.2390 压缩）、Metal/Vulkan GPU 10-bit `P010`（PQ/HLG/BT.2020）回读、`Muxer` 写回 `mdcv`/`clli` 静态 HDR 元数据、以及全编码器 `RGB→YUV` BT.2020 NCL 矩阵（macOS arm64 实机全链路验收通过）。
3. ~~**专业像素格式与图片/动图长尾兼容**~~ — **✅ 已完成**：
   - ✅ **已完成**：10-bit 4:2:2 / 4:4:4（ProRes 422 HQ / 相机高规格素材）、带 Alpha 通道视频（ProRes 4444 / WebM VP9 Alpha）解码与 GPU/CPU 渲染；
   - ✅ **已完成**：纯 C++20 零依赖无头 ICC v2/v4 Profile 色彩管理（[`icc_profile.cpp`](../src/yacut/core/icc_profile.cpp)）与 `soft_image_decoder.cpp` 多流主图挑选 + 10-bit HEIC/AVIF/HDR/CICP 稳定解码；
   - ✅ **已完成**：动图 **GIF / APNG / Animated WebP**（自研 RIFF `ANIM`/`ANMF` 画布合成器 [`animated_webp.cpp`](../src/yacut/ffmpeg/animated_webp.cpp)）全多帧时间轴播放与精确 Seek。
4. **专业音频 DSP 与文字/图形特效（剩余 P1 创作层）**：
   - ✅ **已完成（`c423d4e`/`0774f65` + Linux ALSA/静音降级）**：精确声道布局保留与正确 ITU-R BS.775 5.1/7.1→2.0 下混、WASAPI/CoreAudio/Linux ALSA·PipeWire 音频输出与无声卡静音播放自动降级；
   - ✅ **已落地（核心音频 DSP 与分析）**：**Signalsmith Stretch（MIT）变速不变调（Time-Stretch，`0.1x–8.0x`）**、**ITU-R BS.1770-4 LUFS 响度测量/两遍归一化与 4× True Peak 限幅**，以及**静音检测与波形包络分析**（[`media_audio_analyze.{hpp,cpp}`](../src/yacut/editor/media_audio_analyze.cpp) 与 `yacut audio analyze` CLI）；⏳ **待补齐**：Audio Ducking 等进阶混音 DSP；
   - ✅ **已落地（特效与混合）**：`EffectOp` `.yafx` 滤镜管线、全部 6 种混合模式（`source_over`/`add`/`multiply`/`screen`/`overlay`/`soft_light`）、外部 **`.cube` 3D LUT** 与 ACES 2.0 / OCIO v2；⏳ **待补齐**：**文字与字幕轨渲染（SRT/ASS）**与 **`MaskApplyOp` 蒙版**。

### 🟢 P2 — 锦上添花（生态扩展与进阶体验）
- **编码扩展**：✅ **均已落地**（**带 Alpha 透明视频导出** `ProRes 4444/XQ · WebM VP9 Alpha · macOS HEVC Alpha`、**WebP 图片编码**、AV1 / VP9 / ProRes 视频编码、WebM / MOV·ProRes / MKV / MP3 导出、Opus / FLAC / ALAC / PCM 音频编码）。
- **先进预览与调色**：✅ **核心已落地**（**ACES 2.0 `WorkingColorSpace::aces_cg` + Bradford CAT + 桌面端 OpenColorIO v2 含内置 ACES 2.0 / 外部 `.ocio` / `.cube` 3D LUT / 相机 Log IDT·ODT**、**SVG / Lottie（ThorVG v1.0.0，`third_party/thorvg`）矢量图层**、**HDR 显示器直通预览（Vulkan HDR10/scRGB SwapChain / macOS Metal EDR）**与 `WorkingColorSpace::{bt709_sdr, display_p3, bt2020_hdr}` 广色域/HDR 线性直通工作空间）；后续按需扩展移动端无 OCIO 依赖的精简 Log/ODT。
- **VVC / H.266 解码**：随通用 FFmpeg 软解架构自动获得软解能力，不单独优化硬解。
- **移动端原生后端**：iOS 15+（VideoToolbox / AudioToolbox / Metal / `IosAudioOutput`）与 Android 8.0+（`AMediaCodec` 硬解硬编 + `AAudioOutput` + `AndroidVideoSurface` Vulkan/CPU）均已落地；剩余鸿蒙 OHOS 原生后端与 Android `AHardwareBuffer` 外部纹理零拷贝（Linux 桌面/嵌入式硬编硬解与 ALSA/PipeWire 音频输出已落地）。

### ⚪ 不必支持（建议明确排除在边界之外）
| 不建议支持的项 | 原因说明 |
| --- | --- |
| **动图 GIF 导出** | 动图 GIF 仅需支持读取解码；导出体积大、256 色画质差且已全面被 WebM（VP9/AV1）/ MP4 替代，明确列为非目标。 |
| **Dolby Vision 原生认证编码 & Profile 5 专有空间** | 需商业授权与闭源 SDK，Profile 5 仅存在于受 DRM 保护的商业流媒体；用户实拍的 8.4/8.1 通过 HLG/PQ 基底层已可 100% 满足。 |
| **H.266 / VVC 编码与专用硬解** | 生态与终端普及度极低、编码算力代价极高、专利许可复杂；未来视 AV2 / VVC 生态演进再定。 |
| **Dolby Atmos / DTS:X 对象级空间音频** | 需商业认证与空间渲染器，非剪辑 CLI 核心诉求；解码 E-AC-3 5.1 基底层并下混立体声即可。 |
| **电影机 RAW（RED R3D / ARRI RAW / BRAW / CinemaDNG）与相机 RAW 解拜耳** | 属于专业达芬奇/Lightroom DI 范畴，SDK 闭源且体量庞大；通常由上游转为 ProRes / Log MP4 后进入剪辑。 |
| **广电专用封装与老旧专有格式（MXF / 隔行扫描广播流 / RealMedia / Flash）** | 偏离 AI Agent 与互联网/移动端视频剪辑主航道；必要时可由外部 FFmpeg 预处理转封装。 |
| **HDR10+ 动态元数据生成与专有调色协议** | 向下完全兼容 HDR10 静态元数据，ROI 极低。 |

---

## 四、“夯实音视频支持”建议实施波次

如果要马上推进“夯实音视频支持”，建议按 **由内向外、先解后编、先通再快** 的顺序分 3 个紧凑迭代执行：

1. **Wave 1（止血与全格式读通 · ✅ 全部收官）**：
   - **✅ 音频软化、声道布局与 Win/Mac 原生编解码（已完成，`36c3775`..`0774f65`）**：落地 `IAudioDecoder`/`IAudioEncoder` HAL、`core::ChannelLayout` 全链路透传与 ITU-R BS.775 下混、Windows Media Foundation / Apple AudioToolbox 原生音频编解码、FFmpeg 通用音频软解/软编（WAV/PCM/Opus/FLAC/Vorbis/ALAC/AC-3/E-AC-3/DTS/WMA/AMR）、WASAPI/CoreAudio 多声道布局、`WAVEFORMATEXTENSIBLE` WAV / MKV 导出及 `AudioMixer` Soft Limiter（Apple 端待 macOS 实机补测）。
   - **✅ 视频解码泛化、全量非 10-bit 像素格式与 Win/Mac 硬解探测（已完成，`cc1a29d`..`5b5131b`）**：移除 H.264/HEVC 白名单，打通非 NALU 包直通（AV1/VP9/VP9 Alpha/VP8/MJPEG/MPEG-4/2/1/WMV1-3/VC-1/GIF/观察性 H.266 VVC）、全量 8-bit 像素格式（Vulkan & Metal 3-plane 复用 + 新增 4-plane YUVA Shader + 零 `libswscale` 边缘格式归一化）、容器多音轨选择/字幕流 Demux/流级 HDR 与 Dolby Vision Profile 5 拦截，以及 Windows D3D11VA 硬解（RTX 3060 Ti 实机验收）与 Apple VideoToolbox 多格式探测回落。
   - **✅ 图片色彩科学修复（已完成）**：修正 WIC / ImageIO / FFmpeg 图片解码的 `TransferFunction::srgb` 标注。
2. **Wave 2（10-bit / ProRes / HDR→SDR 全链路打通 · ✅ 全部收官）**：
   - ✅ 打通 7 种 10-bit 核心格式（`p010` / `yuv420p10le` / `yuv422p10le` / `yuv444p10le` / `yuva420p10le` / `yuva422p10le` / `yuva444p10le`）与纯 C++ 12/16-bit 归一化（零 `libswscale`），覆盖 Windows D3D11VA 10-bit `P010`（实机 RTX 3060 Ti 验收 HEVC Main10 / VP9 Profile 2 / AV1 10-bit）、Apple VideoToolbox 10-bit `P010`（`x420`/`xf20` 零拷贝 Metal + ProRes 探测）与 FFmpeg 软解（含 **ProRes 422 / 4444 Alpha**）。
   - ✅ 打通容器流级 `HdrStaticMetadata`（`mdcv`/`clli`）透传至 GPU/CPU 色彩转换器。
   - ✅ 在 `color_math.hpp`、Vulkan GLSL、Metal MSL 与 CPU 落地统一 **PQ (ST 2084) / HLG (ARIB STD-B67 + BT.2100 OOTF) EOTF + ITU-R BT.2390 EETF 色调映射 + BT.2020→BT.709 亮度保持色域裁剪 → SDR / 线性 BT.709**，iPhone HLG / Dolby Vision 8.4/8.1 / 安卓 HDR10 素材开箱即用。
3. **Wave 3（桌面 & 嵌入式硬件编码、10-bit HDR 闭环、零拷贝直通与图片/动图兼容 · ✅ 全部收官）**：
   - ✅ 已落地 `ISSUE-22`：`YACutExporter` 接入 `BackendRegistry(BackendKind::encoder)`，完成 Apple VideoToolbox（H.264/HEVC 8&10-bit/ProRes/AV1 + **Metal IOSurface 零拷贝直通**）、Windows（NVENC/QSV 含 VP9/AMF/MF + **D3D11VA↔Vulkan 外部显存导入**）与 Linux（NVENC/VA-API 含 VP9/V4L2 M2M + **VA-API DMA-BUF↔Vulkan 外部显存导入**）及 `YACUT_ALLOW_GPL_CODECS` 许可分流软编；
   - ✅ 已落地 **10-bit HDR 完整闭环**：`WorkingColorSpace::bt2020_hdr`/`display_p3` 广色域/HDR 线性直通工作空间、Metal/Vulkan GPU 10-bit `P010` 回读、`Muxer` 写回 `mdcv`/`clli` 与编码器 BT.2020 NCL 矩阵；
   - ✅ 已落地 WebM（VP9/AV1+Opus）、MOV（ProRes）、MP3 导出、Linux ALSA/PipeWire 音频输出与静音自动降级，以及无头 ICC v2/v4、HEIC/AVIF 10-bit 主图挑选与 **GIF / APNG / Animated WebP** 多帧时间轴播放；
   - ✅ 已落地 **HDR 监视器直通预览**（macOS Metal EDR `RGBA16Float + ExtendedLinear*` & Win/Linux Vulkan HDR10 ST.2084 / scRGB SwapChain + `VK_EXT_hdr_metadata`）与 **WebP 图片编码**（FFmpeg `libwebp` 优先 + 内置纯 C++ RFC 9649 无损 `VP8L` 兜底，贯通 `YACutGrabber`/`MediaGrabber`）；
   - ✅ 已落地 **Lottie 矢量动画**（MIT ThorVG v1.0.0）、**带 Alpha 透明视频导出**（ProRes 4444/XQ `.mov`、WebM/MKV VP9 Alpha、macOS VideoToolbox HEVC Alpha）与 **ACES 2.0 + Bradford CAT + 桌面端 OpenColorIO v2（BSD-3）+ `.cube` 3D LUT**（ACEScct Log Shaper + 65³ 3D LUT 全链路接入 Vulkan/Metal/CPU，Windows + RTX 3060 Ti 实机 **642/642** 单测与 **35/35** 压测全通）；
   - ✅ 已落地移动端原生后端 **iOS 15+**（复用 Apple VideoToolbox / AudioToolbox / Metal + `IosAudioOutput`）与 **Android 8.0+**（NDK `AMediaCodec` H.264/HEVC/VP9/AV1 硬解与 H.264/HEVC 硬编 + `AAudioOutput` + `AndroidVideoSurface` Vulkan/CPU，纯 LGPL FFmpeg 自动回落）；
   - ⏳ 后续按需扩展：鸿蒙 OHOS 原生后端、Android `AHardwareBuffer` 外部纹理零拷贝与移动端精简内置 Log/ODT。

---

## 五、音频 DSP 跨平台许可库选型与各平台原生替代评估（按当前临时 AGPLv3 + 商业双许可评估）

### 1. 跨平台 Permissive 音频 DSP 库选型矩阵

音频 DSP 领域**全 Permissive（MIT / BSD / Apache-2.0，商业闭源与当前临时 AGPLv3 双许可零障碍）**生态成熟，多数库为极轻量的纯 C/C++ 或 Header-only 实现：

| DSP 能力 | 推荐跨平台库 | 许可证 | 特点与接入成本 | 是否建议自研 |
| --- | --- | --- | --- | --- |
| **变速不变调（Time-Stretch / Pitch）** | **Signalsmith Stretch** | **MIT** | 现代 C++ Header-only（零依赖），基于相位声码器，人声与音乐音质均明显优于传统 WSOLA；支持多声道与实时流式 | ❌ 算法调优难，直接引库 |
| **响度测量 / 归一化（LUFS & True Peak）** | **libebur128** | **MIT** | EBU R128 / ITU-R BS.1770-4 行业标准 C 实现（瞬间/短期/综合响度、LRA、4x 过采样 True Peak），体积极小 | ❌ 标准细节繁琐（K-weighting + gating），直接引库 |
| **轻量人声降噪（Denoise）** | **RNNoise**（Xiph） | **BSD-3-Clause** | 开源 GRU 神经降噪，纯 C 无推理框架依赖，权重仅 ~100KB，48kHz CPU 极快（适合口播实时预览） | ❌ 神经网络权重 |
| **高质量人声降噪（进阶）** | **DeepFilterNet**（经 ONNX Runtime / C FFI） | **MIT / Apache-2.0** | 音质明显优于 RNNoise，但模型和算力较重，适合离线导出或可选插件 | ❌ |
| **FFT（频谱 / 相位声码器 / 卷积）** | **PocketFFT** 或 **PFFFT** | **BSD-3** / **BSD-like** | PocketFFT（Header-only，任意长度）；PFFFT（SSE/AVX/NEON SIMD 极快，适合 2^n 长度） | ❌ |
| **高质量重采样（去 FFmpeg 时）** | **libsamplerate** / **SpeexDSP** / **r8brain-free-src** | **BSD-2** / **BSD-3** / **MIT** | `libsamplerate` 自 2016 年已从 GPL 转为 BSD-2；桌面端现有动态链接 LGPL `libswresample`，无 FFmpeg 商业裁剪版时再替换 | ❌ |
| **多轨混音 / 增益 / 淡入淡出 / 软限幅 / 压缩器 / 门限 / Ducking / 参数 EQ / 波形包络 / 静音检测** | **引擎内纯 C++20 自研**（底层可选 **Google Highway** `Apache-2.0` 做便携 SIMD） | 自有 | 算法清晰、状态可控，需与时间轴关键帧与 Sample 级 Seek 精准对齐；几百行即可零依赖贴合引擎 | ✅ **强烈建议自研**（EQ 用 Audio EQ Cookbook 双二阶 Biquad；压缩/Ducking 用 RMS/Peak 包络跟随 + Lookahead） |

> [!WARNING]
> **许可证与架构避坑清单（不建议引入）：**
> - **Rubber Band**：GPL v2+（商业闭源需单独付费授权）。
> - **SoundTouch**：LGPL v2.1（静态链接或移动端商业闭源不友好）。
> - **FFTW**：GPL v2+（商用需付费）。
> - **Bungee**：MPL-2.0（文件级弱传染，修改源码需开源对应文件；`Signalsmith Stretch` 的 MIT 更干净）。
> - **WebRTC APM（AEC / NS / AGC）**：BSD-3，但体量庞大且面向 VoIP 实时窄带通话优化，对音乐与非编剪辑音质有损，不适合作为 NLE 通用 DSP 底座。

### 2. 各平台原生系统 API 替代评估

| 平台与系统框架 | 提供的原生 DSP 能力 | 优缺点与 NLE 适配度 |
| --- | --- | --- |
| **macOS / iOS**<br>`Accelerate (vDSP)` + `AudioToolbox (AudioUnit)` | • **`vDSP`**：极快的向量混音、增益、Biquad 滤波、FFT、卷积、矩阵运算（Apple Silicon AMX/NEON 深度优化）<br>• **`AudioUnit`**：内置 `kAudioUnitSubType_NewTimePitch`（高质量变速不变调）、`DynamicsProcessor`、`NBandEQ`、`PeakLimiter` | **`vDSP` 极适合作为底层向量加速原语**；`NewTimePitch` 音质好但仅限 Apple 端，离线逐帧精确 Seek 与状态重置不如纯 C++ 库可控。 |
| **Windows**<br>`Media Foundation` / `XAudio2 (XAPO)` / `Voice Capture DSP` | • `CLSID_CResamplerMediaObject`（系统重采样）<br>• `XAPO`（面向游戏实时图，无离线 LUFS / 高质量 Time-Stretch）<br>• 系统**无**内置高质量变速不变调或 EBU R128 响度 API | **不适合作为 NLE DSP 底座**；Windows 下纯 C++ + AVX2 / Highway 更快、更稳、更易单测回归。 |
| **Android**<br>`DynamicsProcessing` / `AudioEffect` | 仅面向实时播放输出的简单 EQ / Limiter / AGC，强绑定 AudioSession | **完全不适用于离线导出与时间轴非线性剪辑**，必须走跨平台 C++ DSP。 |
| **鸿蒙 NEXT / Linux** | 基本无离线音频 DSP 系统 API（仅底层音频 IO） | 必须走跨平台 C++ DSP。 |

### 3. 架构落地建议

对于 NLE（尤其是 AI Agent 自动化剪辑、预览与导出比特一致、跨平台同一草稿听感一致），音频 DSP 与视频编解码的策略应明确区分：
- **视频编解码**：算力重 + 专利复杂 → **平台原生硬件优先**；
- **音频 DSP**：算力轻（单核 CPU 可同时承载数十轨 48kHz 浮点处理），但强依赖**采样级确定性（Deterministic）与跨平台一致性** → **算法层应 100% 跨平台统一**，仅在最底层的向量算子处按平台接入 SIMD 加速。

推荐极简零法务负担落地方案（总代码增量 < 300KB）：
1. **变速不变调（P1，✅ 已落地）**：已接入 **`Signalsmith Stretch` + `Signalsmith Linear`（MIT，Header-only）**；
2. **响度分析 / 归一化（P1）**：接入 **`libebur128`（MIT）**；
3. **可选一键降噪（P2）**：接入 **`RNNoise`（BSD-3）**；
4. **EQ / 压缩 / 软限幅（已落地）/ 自动闪避 Ducking / 静音检测 / 波形包络**：**引擎内纯 C++20 自研**，原生支持关键帧参数驱动与精确 Seek；
5. **底层向量算子加速（按需）**：在 [`audio_mixer.cpp`](../src/yacut/core/runtime/audio_mixer.cpp) 等热点抽离向量内核——macOS/iOS 调系统 **`Accelerate / vDSP`**，Windows/Linux/Android 走 **AVX2 / NEON**（或 Google Highway）。
