# NLE 行业标准工作流、交付规范审计与 Preset 体系方案

> **状态**：已落地（`src/yacut/editor/presets.{hpp,cpp}` 与 `tests/unit/presets_test.cpp`）  
> **关联模块**：`yacut::editor`、`yacut::core`、`yacut::hal`、`yacut::draft`  
> **关联文档**：[export.md](export.md)、[cover_export_design.md](cover_export_design.md)、[media_format_support_matrix.md](media_format_support_matrix.md)、[roadmap.md](roadmap.md)

---

## 1. 背景与目标

YACut 底层已具备完整的色彩工作空间（BT.709 / Display P3 / BT.2020 HDR / ACES 2.0 `ACEScg` + OpenColorIO v2）、全平台硬软视频/音频编解码、透明 Alpha 导出、有理帧率以及容器级 HDR 静态元数据（`mdcv`/`clli`）写回能力。为补齐原有零散 `ResolutionPreset` / `VideoQualityPreset` / `EncoderSpeedPreset` 之外的组合级配置能力，本文档沉淀并落地了面向**创作工作流意图**与**互联网/影视平台交付规范**的 Preset 体系（`src/yacut/editor/presets.{hpp,cpp}`）。

本文档完成两件事：
1. 梳理 NLE 与音视频领域主流的互联网工业级标准（色彩管理、音频响度、平台编码与中间母版交付）；
2. 审计 YACut 源码现状与能力边界，提出 **Workflow（Editor 初始化）+ Export（平台交付）+ Preflight（跨层一致性校验）** 的 Preset 体系方案，供 C++ SDK、桌面 UI 与未来 `yacut-cli` / AI Agent 共用。

---

## 2. 行业标准与平台交付规范梳理

### 2.1 色彩管理标准（Color Pipeline）

| 层级 | 工业标准 | 核心参数 | 适用场景 |
| --- | --- | --- | --- |
| **互联网通用 SDR** | **ITU-R BT.709** + BT.1886 | Rec.709 原色 / Gamma ~2.4（`colr` nclx `1-1-1`）/ BT.709 矩阵 / Limited (16–235) | YouTube / TikTok / 抖音 / B站 / Web 绝大多数 SDR 分发 |
| **消费级广色域** | **Display P3** (D65) | P3 原色 / sRGB 或 BT.709 传递 | Apple 生态（macOS / iOS）、移动端高饱和内容 |
| **互联网 HDR** | **HDR10 (PQ)** / **HLG** | BT.2020 原色 / ST.2084 PQ 或 ARIB STD-B67 HLG / 10-bit 4:2:0 / 静态元数据 `mdcv`+`clli`（参考白 203 nits, ITU-R BT.2408） | YouTube 4K HDR、iPhone HDR（DV 8.4 HLG 基底层）、高端流媒体 |
| **影视 / 高端工业** | **ACES 2.0 (OpenColorIO v2)** | 相机 Log 经 **IDT** → 场景线性 **`ACEScg` (AP1, Float16)**（调色局部可用 `ACEScct`）→ 末端 **Output Transform (RRT+ODT)** 一源多出 SDR / P3 / HDR | Netflix / 广告 / 电影级后期、多母版统一交付 |

### 2.2 音频响度与采样规范（Loudness & Audio）

视频领域采样率工业统一为 **48 kHz**；响度基于 **ITU-R BS.1770-4**（K-加权测算）：

| 平台 / 标准 | 综合响度目标 | 真峰值上限（True Peak） | 备注 |
| --- | --- | --- | --- |
| **YouTube / TikTok / 抖音 / Reels / Shorts / B站** | **-14 LUFS**（国内部分平台 -14 ~ -16 LUFS） | **≤ -1.0 dBTP** | 超标通常被平台自动压低，低于一般不抬升 |
| **Apple Podcasts / 播客** | **-16 LUFS** | **≤ -1.0 dBTP** | 立体声或单声道人声友好 |
| **欧洲广电 EBU R128** | **-23 LUFS** | **≤ -1.0 dBTP** | 欧美广播电视强制标准 |
| **北美广电 ATSC A/85 / 中国广电 GY/T 262** | **-24 LKFS** | **≤ -2.0 dBTP** | 广电播出标准 |
| **Netflix 流媒体剧集** | **-27 LKFS**（Dialogue-gated 对白门控，±2 LU） | **≤ -2.0 dBTP** | 48 kHz / 24-bit PCM（母版） |

### 2.3 主流平台编码与母版交付规范

| 目标平台 / 场景 | 容器与封装 | 视频编码与结构 | 码率 / 画质参考 | 音频要求 |
| --- | --- | --- | --- | --- |
| **YouTube (SDR)** | MP4 (`+faststart`) | H.264 High 8-bit，4:2:0，Closed GOP（官方推荐 0.5×fps，工程常用 1–2s），2 B-frames，BT.709 `1-1-1` | 1080p30 ~8 Mbps / 1080p60 ~12 Mbps；4K30 ~35–45 Mbps / 4K60 ~53–68 Mbps | AAC-LC 48 kHz Stereo 384 kbps（5.1 512 kbps） |
| **YouTube (HDR)** | MP4 (`+faststart`) | HEVC Main10 / AV1 / VP9 10-bit，BT.2020 + PQ/HLG + `mdcv`/`clli` | 约比同规格 SDR 高 25%（4K60 ~66–85 Mbps） | 同上 |
| **TikTok / 抖音 / Reels / Shorts** | MP4 (`+faststart`) | 9:16 竖屏 **1080×1920** CFR（30/60fps；平台普遍二次转码，直出高码率 1080p 往往优于 4K 被压糊），H.264 High 8-bit（BT.709）或 HEVC Main10（HLG HDR） | 1080p30 10–15 Mbps / 1080p60 15–20 Mbps | AAC-LC 48 kHz 128–192 kbps |
| **B站 / 国内长视频** | MP4 (`+faststart`) | H.264 High / HEVC Main10 / AV1，60fps 友好 | 1080p60 8–16 Mbps；4K60 20–40 Mbps | AAC-LC 48 kHz 192–320 kbps |
| **Netflix / 后期中间母版 (Mezzanine)** | 正式交付为 **IMF (MXF + JPEG 2000)**；NLE 后期交换事实标准为 **MOV** | **ProRes 422 HQ**（10-bit 4:2:2 All-Intra）或 **ProRes 4444 / XQ**（10/12-bit 4:4:4 + Alpha） | ProRes 固定画质档位 | 无压缩 PCM 48 kHz（24-bit / 32-bit float） |
| **Web 透明动效 / 贴纸** | WebM / MOV | VP9 Alpha（`alpha_mode=1`）/ Apple HEVC Alpha（`'muxa'`） | 中高 VBR/CQ | Opus 48 kHz / AAC-LC |

---

## 3. YACut 工程现状审计

### 3.1 已就绪底座能力

- **Editor 工作空间与色彩管理**（`src/yacut/editor/editor.hpp`、`src/yacut/core/color_management.hpp`、`src/yacut/core/ocio_color_backend.cpp`）：
  - 支持 `WorkingPrecision`（`auto_detect` / `bit8` / `float16`）；
  - 支持 `WorkingColorSpace`（`bt709_sdr` / `display_p3` / `bt2020_hdr` / `aces_cg`）；
  - 桌面端内置 OpenColorIO v2（自动选取 ACES 2.0 Studio/CG 配置 + 外部 `.ocio` + `.cube` + 65³ ACEScct Log Shaper 3D LUT）；移动端走轻量 Bradford CAT + `.cube`；
  - `hal::ColorPrimaries` / `TransferFunction` 已覆盖 S-Log3 / LogC3 / LogC4 / Apple Log / Canon Log2 / V-Log / D-Log 与 PQ / HLG / ACES AP0·AP1；
  - 有理帧率 `core::RationalFps` 全链路贯通（精确支持 `24000/1001`、`30000/1001`、`60000/1001` 等）并自动推导零误差 MP4 `timescale`。
- **导出编码与封装原语**（`src/yacut/editor/exporter.hpp`、`src/yacut/hal/video_encoder.hpp`）：
  - 容器：`mp4` / `mov` / `mkv` / `webm` / `m4a` / `mp3` / `wav` + `fast_start` + `mdcv`/`clli` 写回 + 原子临时文件提交；
  - 视频：`h264` / `hevc` / `av1` / `vp9` / `prores`（Proxy / LT / 422 / 422 HQ / 4444 / 4444 XQ），码控（`preset_auto` / `constant_quality` / `vbr` / `cbr`）、`keyframe_interval`（含 All-Intra `0`）、`max_b_frames`、`closed_gop`、`ColorInfo`、`hdr_metadata`、`preserve_alpha`、`FillMode`；
  - 音频：`aac_lc` / `mp3` / `pcm_s16le` / `pcm_f32le` / `flac` / `opus` / `alac`，采样率、声道布局（含 5.1 与 BS.775 下混）、码率。

### 3.2 审计识别的 5 项缺口与边界

1. **音频响度归一化（LUFS / True Peak）已落地**：`src/yacut/core/dsp/loudness.{hpp,cpp}` 已实现零依赖 ITU-R BS.1770-4 `LoudnessMeter`（K-加权、门控综合/瞬时/短期响度、4× 过采样真峰值）与 `TruePeakLimiter`；`YACutExporter`（WAV 与复用封装导出）在配置 `ExportAudioOptions::target_lufs` 时自动执行两遍响度归一化（增益限幅 `[-24, +24] dB`，并按 `true_peak_limit_dbtp` 默认 `-1.0 dBTP` 砖墙限幅，静音直通防噪底放大）。
2. **广电正式母版容器（MXF / IMF / JPEG 2000）不在工程边界内**：见 [media_format_support_matrix.md](media_format_support_matrix.md)，且无 24-bit PCM 与 Dolby Vision 动态 RPU 编码。面向影视/Netflix 后期链的合理定位是 **ACES 2.0 色彩工作流 + ProRes 422 HQ / 4444 (MOV + PCM f32le) 中间母版 + HDR10 (HEVC Main10 + `mdcv`/`clli`) 交付/审片**。
3. **Editor 与 Export 跨层一致性校验（已落地）**：`validate_preset_compatibility()` 已在 `src/yacut/editor/presets.{hpp,cpp}` 实现，可在导出启动前检测 Editor（如 `bt709_sdr` / `bit8`）与 HDR10/HLG 导出配置错配、以及 `-DYACUT_ALLOW_GPL_CODECS=OFF` 无硬编选 HEVC 等场景并提前告警。
4. **自动码率估算未区分 HDR 10-bit 与平台 VBV 约束**：`estimate_auto_video_bitrate`（`src/yacut/hal/video_encoder.hpp`）为线性 `width * height * fps * bpp`，平台级 Export Preset 宜直接给出经过验证的 VBR（`target_bitrate_bps` + `max_bitrate_bps`）或 CQ 参数。
5. **草稿 JSON 尚无工程级 Workflow 元数据**：`draft_json_codec.cpp` 目前顶层仅解析 `version`、`canvas`、`assets`、`tracks`、`params`，仍不含 `fps` / `workflow_preset`；后续 CLI / Agent 场景如需草稿自包含工作流配置，可作为可选字段扩展。
6. **平台封面交付规范与导出联动待落地**：当前 Export Preset 覆盖了视频、色彩、响度与音频规格，各平台封面（YouTube / B站 / 抖音·TikTok / 小红书 / 微信视频号 / Reels / 播客）的技术格式、安全区与外置/内嵌导出设计已沉淀于 [cover_export_design.md](cover_export_design.md)，后续随 `ExportCoverOptions` 接入。

---

## 4. Preset 体系设计方案

### 4.1 核心原则

- **两层正交（Workflow ≠ Export）**：Editor 初始化 Preset 决定内部计算空间（色彩、精度、时间基准）；Export Preset 决定目标交付格式。一份 ACES 2.0 工程可无损复用并依次导出 YouTube HDR10、TikTok SDR 与 ProRes 422 HQ 中间母版。
- **Preset-as-Factory（预填充 + 可覆写）**：Preset 为纯 C++ 构造器，产出标准 `EditorConfig` / `ExportConfig`，不锁死底层字段；调用方可在返回后覆写 `output_path`、码率、分辨率、帧率等任意参数。
- **单一真值（SSOT）**：落地于 `src/yacut/editor/presets.hpp` 与 `src/yacut/editor/presets.cpp`（零平台 SDK 依赖），同时提供强类型枚举与字符串 ID 查表（如 `"youtube_4k_hdr10"`），供 C++ SDK、桌面预览 App 与未来 `yacut-cli` 统一复用。

### 4.2 Layer 1：Editor / Workflow 初始化 Preset

| Preset ID | 典型场景 | `WorkingColorSpace` | `WorkingPrecision` | 默认 `fps` | `ColorManagementConfig` | 参考画布 |
| --- | --- | --- | --- | --- | --- | --- |
| `sdr_rec709` | 通用互联网 SDR 剪辑（默认） | `bt709_sdr` | `auto_detect` | `30/1` | 关闭（内置 BT.2390 HDR→SDR） | 1920×1080 |
| `short_video_vertical` | TikTok / 抖音 / Reels 竖屏 | `bt709_sdr` | `auto_detect` | `30/1` | 关闭 | 1080×1920 |
| `display_p3_wide` | Apple / 消费级广色域 | `display_p3` | `float16` | `30/1` | 关闭 | 1920×1080 / 3840×2160 |
| `hdr_bt2020` | HDR10 / HLG 直通剪辑 | `bt2020_hdr` | `float16` | `30/1` | 关闭（线性 203 nits 直通） | 3840×2160 |
| `aces_2_0_cinema` | 影视 / 广告 / 多母版 ACES 流程 | `aces_cg` | `float16` | `24000/1001` | `enabled=true`（桌面自动用 OCIO ACES 2.0 Studio） | 3840×2160 |

### 4.3 Layer 2：Export 交付 Preset（17 档）

> **短边自适应策略**：YouTube / B站等清晰度档位 Preset 使用 `ExportVideoOptions::resolution_preset`（`p1080` / `p2160_4k`，`width = height = 0`），自动按草稿 `canvas` 宽高比对齐短边（如 16:9→`1920×1080`、9:16→`1080×1920`），避免无端加黑边；`tiktok_1080p_vertical` 保留强竖屏 `1080×1920`。同时，当导出尺寸与 `canvas` 同比例且更小时（如 4K 草稿导出 1080p），`Exporter` 自动将管线有效渲染分辨率降至目标尺寸以省 4× 算力并保持 GPU 零拷贝硬编直通。

| 分组 | Preset ID | 容器 | 视频规格 | 色彩与 HDR | 音频规格 |
| --- | --- | --- | --- | --- | --- |
| **平台 SDR** | `youtube_1080p_sdr` | MP4 (`fast_start`) | H.264 High, 1080p, Closed GOP 2s, 2 B-frames, VBR 10–15 Mbps | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 384kbps |
| **平台 SDR** | `youtube_4k_sdr` | MP4 (`fast_start`) | H.264 High, 4K, Closed GOP 2s, 2 B-frames, VBR 40–60 Mbps | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 384kbps |
| **平台 SDR** | `tiktok_1080p_vertical` | MP4 (`fast_start`) | H.264 High, 1080×1920, 30fps, VBR 12 Mbps (max 18 Mbps) | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 192kbps |
| **平台 SDR** | `bilibili_1080p60` | MP4 (`fast_start`) | H.264 High, 1080p, 60fps, VBR 12–16 Mbps | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 320kbps |
| **平台 SDR** | `bilibili_4k60` | MP4 (`fast_start`) | HEVC Main, 4K, 60fps, VBR 25–40 Mbps | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 320kbps |
| **平台 SDR** | `web_compat_h264` | MP4 (`fast_start`) | H.264 Main/High, `preset_auto` standard | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 192kbps |
| **平台 SDR** | `web_modern_av1` | MP4 (`fast_start`) | AV1 8-bit, `preset_auto` high（免专利软硬编） | BT.709 SDR Limited 8-bit | AAC-LC 48kHz 192kbps |
| **平台 HDR** | `youtube_4k_hdr10` | MP4 (`fast_start`) | HEVC Main10, 4K, 10-bit, VBR 50–75 Mbps | BT.2020 + PQ + BT.2020 NCL Limited + 默认 1000-nit `mdcv`/`clli` | AAC-LC 48kHz 384kbps |
| **平台 HDR** | `mobile_hdr_hlg` | MP4 (`fast_start`) | HEVC Main10, 10-bit, VBR 高画质 | BT.2020 + HLG + BT.2020 NCL Limited | AAC-LC 48kHz 192kbps |
| **影视母版/审片** | `master_prores_422_hq` | MOV | ProRes 422 HQ, 10-bit 4:2:2, All-Intra；字幕默认 `mode=none` + `sidecar=srt` | BT.709 SDR Limited 10-bit（`bt709_sdr_limited_10bit()`） | PCM `f32le` 48kHz |
| **影视母版/审片** | `master_prores_4444_alpha` | MOV | ProRes 4444, 10-bit 4:4:4, `preserve_alpha=true`；字幕默认 `mode=none` + `sidecar=srt` | Straight Alpha | PCM `f32le` 48kHz |
| **影视母版/审片** | `proxy_prores` | MOV | ProRes Proxy, 10-bit, All-Intra | BT.709 Limited | PCM `s16le` 48kHz |
| **透明动效** | `alpha_webm_vp9` | WebM | VP9 Alpha, `preserve_alpha=true` | Straight Alpha + BT.709 | Opus 48kHz 128kbps |
| **透明动效** | `alpha_apple_hevc` | MOV | HEVC Alpha (`'muxa'`, 仅 macOS VideoToolbox) | Straight Alpha + BT.709 | AAC-LC 48kHz 192kbps |
| **纯音频 / Agent** | `audio_master_wav` / `audio_podcast_m4a` / `audio_asr_16k_wav` | WAV / M4A | `video.enabled = false`（`audio_master_wav` 字幕默认 `mode=none` + `sidecar=srt`） | — | PCM `f32le` 48kHz / AAC 48kHz 192k / PCM `s16le` 16kHz Mono |

### 4.4 Layer 3：跨层一致性 Preflight 校验

提供纯函数 `validate_preset_compatibility(const EditorConfig&, const ExportConfig&, const PreflightEnvironment& = default_preflight_environment())`（2 个必填参数 + 1 个带默认值的 `PreflightEnvironment`），在真正启动导出前产出结构化诊断（`info` / `warning` / `error`）：
- **色彩空间降级/错配**：`EditorConfig` 为 `bt709_sdr` 或 `bit8`，但 `ExportConfig` 为 HDR10/HLG → `warning`（提示高光已截断，建议切 `hdr_bt2020` 或 `aces_2_0_cinema`）；HDR 导出挂载展示级 `creative_lut_cube_path` → `warning`；
- **画幅/容器/平台/许可预检**：奇数宽高、纯音频容器开视频、容器与编码器不兼容、非 macOS 选用 `alpha_apple_hevc` → `error`；显式导出宽高与草稿 `canvas` 比例偏差 > 1% → `warning`（`video.aspect_ratio_mismatch`）；`YACUT_ALLOW_GPL_CODECS=OFF` 且无硬编 → `warning` 并推荐 `web_modern_av1`；
- **响度校验与生效**：`ExportAudioOptions::target_lufs` 与 `true_peak_limit_dbtp`（默认 `-1.0 dBTP`）已由 `YACutExporter` 两遍响度归一化真实执行，不再输出占位提示。

---

## 5. 术语速查附录

- **`nclx`（Non-Constant Luminance, Extended）**：ISO BMFF（MP4/MOV）容器 `colr` box 中的色彩标签类型，由三个标准数字（ISO/IEC 23091-2 / CICP）加 1 个 Range 标志组成：`Primaries - Transfer - Matrix`（如 SDR BT.709 的 `1-1-1` Limited、HDR10 PQ 的 `9-16-9` Limited、HLG 的 `9-18-9` Limited）。播放器与平台转码器据此决定如何解码显色，避免偏色或灰蒙。
- **`LUFS` / `LKFS`**：人耳感知响度单位（`Loudness Units / Loudness K-weighted relative to Full Scale`），基于 ITU-R BS.1770 K-加权算法测算。**两者数值定义完全等价（1 LUFS = 1 LKFS）**，仅地区习惯不同（欧洲 EBU 称 LUFS，北美 ATSC / Netflix 称 LKFS）。
- **`MXF` / `IMF`**：广电与好莱坞工业母版封装标准。**MXF**（SMPTE ST 377）是电视台/后期机房的通用音视频容器；**IMF**（Interoperable Master Format，SMPTE ST 2067）是 Netflix/迪士尼等流媒体与片厂的**多版本母版分发包规范**（以 MXF 承载无损/近无损 JPEG 2000 视频与多语种 PCM 音轨，辅以 XML 清单 `CPL`/`PKL`/`ASSETMAP` 实现一源多地区复用）。
