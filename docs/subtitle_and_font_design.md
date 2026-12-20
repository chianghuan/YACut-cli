# YACut.CLI 字幕与字体能力架构设计、平台选型与许可合规矩阵

> **状态**：Phase 1A 已完成（`feat/subtitle-and-font`）；Phase 1B（`TextRenderOp` 硬烧录渲染）规划中  
> **基准日期**：2026-12-21  
> **许可评估口径**：沿用仓库当前 **AGPL-3.0-or-later + 商业闭源双许可**（见 [`LICENSE-COMMERCIAL.md`](../LICENSE-COMMERCIAL.md) 与 [`media_format_support_matrix.md`](media_format_support_matrix.md)）。核心渲染底座要求商业闭源构建（`-DYACUT_ALLOW_GPL_CODECS=OFF`）**零 GPL 污染**、静态链接优先选用 MIT / BSD / Apache-2.0 / FTL / zlib / ISC 许可库；LGPL 库若引入须严格动态链接或置为可选构建开关。  
> **免责声明**：本文中的软件与字体许可汇总基于各项目公开协议的工程合规梳理，不构成正式法律意见；商业发行前仍应由法务对照对应版本原始 `LICENSE` 文件做最终核验。

---

## 一、总体模块划分

结合 `yacut-cli` 现有分层（`core` / `draft` 三段式不可变模型 / `RenderPlan` / `effect` `.yafx` / `hal` Metal·Vulkan·CPU / `apps/yacut_cli`），字幕与字体能力划分为 **7 个大模块**：

```mermaid
flowchart TB
    M7["7. 字幕 I/O 与 Agent-Native CLI<br/>SRT/VTT/ASS 解析 · 软字幕封包 · 命令行闭环"]
    M4["4. 草稿数据模型与时间线接入<br/>L3 字体资产 · L2 文本片段 · L1 热更样式与校验"]
    M6["6. 文字动效与词级时间驱动<br/>入出场/逐字动效 · 卡拉OK词级高亮 · 联动 .yafx"]
    M5["5. 渲染管线集成与缓存<br/>RenderPlan 算子 · 静态纹理/Atlas 缓存 · HDR 色彩"]
    M3["3. 字形光栅化与样式合成<br/>Bitmap/SDF/轮廓 · 多级描边/阴影/底板 · Emoji"]
    M2["2. 文本塑形与排版引擎<br/>BiDi/分段 · Shaping · CJK 断行 · 几何包围盒"]
    M1["1. 字体资产与管理<br/>加载/系统发现 · Fallback 链 · 确定性快照"]

    M7 --> M4
    M4 --> M6
    M4 --> M5
    M6 --> M5
    M5 --> M3
    M3 --> M2
    M2 --> M1
```

### 各模块职责边界

| 模块 | 建议归属目录 | 核心职责 | 与现有引擎的衔接点 |
| --- | --- | --- | --- |
| **1. 字体资产与管理** | `src/yacut/text/` + `src/yacut/platform/` | 工程随附字体加载（`.ttf`/`.otf`/`.ttc`/`.woff2`）、内置兜底字体、可选 OS 系统字体发现、Family/Weight/Variable Font 匹配、多级 Fallback 链（中英/CJK/Emoji/生僻字）、线程安全不可变快照 | 参照 `EffectPackageRegistry` 的 `clone_snapshot()` 模式，支撑 `retarget` / `clone()` 并发安全 |
| **2. 文本塑形与排版引擎** | `src/yacut/text/`（纯逻辑，零 GPU 依赖） | UTF-8 解析、Unicode BiDi（双向文本）、Script/富文本 Span 切分、Shaping（Glyph ID/Kerning/Ligature/Tracking）、UAX #14 断行（含 CJK 避头尾与标点）、对齐与行高、可选竖排、整体与逐字/逐词几何度量 | 整体包围盒直连 `query_clip_bounds` / `hit_test`；逐词坐标供卡拉 OK 与动效消费 |
| **3. 字形光栅化与样式合成** | `src/yacut/text/` | 位图/SDF/矢量轮廓提取、Glyph Atlas 缓存、填充（纯色/渐变）、多级描边（外描边防尖刺）、阴影（偏移/模糊）、背景框/圆角胶囊底板、下划线/删除线、彩色 Emoji | sRGB 字形正确转入线性预乘工作空间（`RGBA16F` / `bt709_sdr` / `bt2020_hdr` / `aces_cg`），支持 HDR **参考白亮度（Reference White，如 203 nits）** |
| **4. 草稿模型与时间线接入** | `src/yacut/draft/` + `docs/schema/` | **L3** 注册字体资产与外部字幕引用；**L2** 新增 `ClipKind::text`（或字幕轨）与时间窗口；**L1** 热更文案/样式/关键帧（修改文字与颜色不重建 L3/L2）；Schema 扩展与离线校验 | 对齐 [`draft_model.hpp`](../src/yacut/draft/draft_model.hpp) 三段式规范与 [`draft.v1.schema.json`](schema/draft.v1.schema.json) |
| **5. 渲染管线集成与缓存** | `src/yacut/editor/` + `src/yacut/hal/` | 新增 `RenderPlan` 文本渲染节点（如 `TextRenderOp`）、静态字幕整帧纹理缓存、动态字幕 Atlas 轻量合成、Metal / Vulkan / CPU 三端像素级一致 | 复用 `LayerTransform`、`blend_mode`、Mask 与 `.yafx` 特效链（文字可直接挂发光/故障风/转场） |
| **6. 文字动效与词级驱动** | `src/yacut/text/` + `src/yacut/core/animation/` | 词级/字级时间戳（对接后续 ASR/STT）、卡拉 OK 扫色与当前词放大高亮、逐字/逐词入出场与循环动效 | 复用 `core::AnimTrack<T>`，与 `.yafx` 形成“排版算几何 + Shader 算视觉特效”分工 |
| **7. 字幕 I/O 与 CLI** | `src/yacut/text/` + `src/yacut/ffmpeg/` + `apps/yacut_cli/` | SRT / WebVTT 导入导出、ASS 样式导入（或可选 `libass` 旁路）、软字幕封包（MP4 `mov_text` / MKV `srt`·`ass`）、Agent CLI 子命令与 `inspect-video` 视觉自检闭环 | 复用 `ffmpeg/muxer` 与 `yacut-cli` 统一 `--json` 信封协议 |

---

## 二、能力 × 跨平台可用库 × 许可合规矩阵

> **架构核心原则**：YACut.CLI 强调**无头 Linux 导出与桌面 macOS / Windows 实时预览像素级一致**。因此，**排版、塑形与字形光栅化核心应优先采用全 6 端一致的跨平台轻量 C/C++ 库**，OS 原生 API 仅用于“系统字体枚举/发现”等外围能力（且在无头或严格确定性模式下可禁用）。

### 2.1 核心能力与跨平台库选型矩阵

| 能力域 | 推荐主方案（全 6 端一致） | Windows | macOS | Linux（桌面/无头/嵌入式） | iOS | Android | 鸿蒙 NEXT | 主方案许可与商业合规 | 备选方案及许可/取舍说明 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **1. 工程内字体文件加载** | **FreeType 2**（内存流/文件直读） | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **FTL（BSD 类，需署名）** / GPLv2 双许可；商业闭源选 FTL 静态链接合规 | `stb_truetype`（MIT/Public Domain）：极简但不支持 CFF2、Variable Font 完整特性、COLR Emoji 与高质量 Hinting |
| **1b. 系统字体发现（可选）** | **OS 原生抽象 + 目录扫描兜底** | ✅ DirectWrite (`IDWriteFontCollection`) | ✅ CoreText (`CTFontManager`) | ✅ `libfontconfig.so.1` 动态加载 → `/usr/share/fonts` 扫描 | ✅ CoreText | ✅ NDK `ASystemFontIterator` (API 29+) → `/system/fonts` | ✅ `OH_Drawing` / 系统字体目录 | Win/Mac/iOS/Android/OHOS 均 OS 原生；Linux `fontconfig` 为 **MIT-style (HPND)** 动态加载 | 严格确定性/无头渲染模式建议关闭系统字体发现，仅使用 L3 显式声明的字体文件 |
| **2a. 文本塑形（Shaping）** | **HarfBuzz** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **Old MIT**（静态链接零障碍，行业事实标准） | DirectWrite / CoreText / Pango（LGPL v2.1+）：跨端字距/行高不一致，不推荐作主排版核 |
| **2b. 双向文本（Unicode BiDi）** | **SheenBidi** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **Apache-2.0**（纯 C、零依赖、极轻、商业闭源静态链接合规） | **FriBidi**（**LGPL v2.1+**，商业闭源须动态链接）；**ICU**（Unicode-3.0，数据文件 ~30MB 偏重） |
| **2c. 断行与字素/词边界（UAX #14 / #29）** | **libunibreak** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **zlib/libpng**（纯 C、零依赖、商业闭源静态链接零障碍） | **ICU**（Unicode-3.0，重）；自研简化规则（难以覆盖完整 CJK 避头尾与复杂 Emoji ZWJ 序列） |
| **3a. 字形光栅化与轮廓提取** | **FreeType 2** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **FTL**（商业闭源合规）；支持灰度/LCD、Variable Font、轮廓 Path、CBDT/COLR | **Skia**（BSD-3，体量过大且与现有 Metal/Vulkan/ACES 管线冲突）；OS 原生光栅化（跨端像素不一致） |
| **3b. 2D 矢量样式合成（描边/渐变/圆角底板/OT-SVG）** | **自研/复用仓库内置 ThorVG** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **MIT**（仓库统一集成 `third_party/thorvg` `v1.0.0` 用于 SVG/Lottie/矢量渲染，零新增外部重依赖） | **Cairo**（LGPL v2.1 / MPL-1.1，偏重）；**Skia**（BSD-3，过重）；GPU MSDF 路径可选 **msdfgen**（MIT） |
| **3c. 彩色 Emoji 渲染** | **FreeType（CBDT/CBLC 位图 + COLRv0/v1）+ ThorVG（OT-SVG）** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **FTL + MIT**（配合开源 Noto Color Emoji 跨端统一） | 系统 Emoji 渲染（Apple/Segoe）存在版权与跨端视觉差异，不适合无头一致渲染 |
| **5. GPU 合成与 HDR 色彩** | **复用 YACut 现有 Metal / Vulkan / CPU Renderer** | ✅ Vulkan + CPU | ✅ Metal + CPU | ✅ Vulkan + CPU | ⏳ Metal + CPU | ⏳ Vulkan + CPU | ⏳ Vulkan + CPU | 自有代码（与 `RGBA16F` / `bt2020_hdr` / `aces_cg` 原生贯通） | — |
| **7a. SRT / WebVTT 解析与生成** | **自研纯 C++20 模块** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | 自有代码（零依赖、易做 Fuzz 模糊测试） | 无须引入第三方库 |
| **7b. ASS / SSA 支持** | **一期：自研解析映射至内部模型**<br>**二期可选：`libass` 旁路** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | 自研零风险；**`libass` 本体为 ISC（等同 MIT）**，但强依赖 **FriBidi（LGPL v2.1+）**，商业闭源引入时须动态链接 FriBidi 并设 `-DYACUT_ENABLE_LIBASS=OFF/ON` 开关 | `libass` 是完整兼容复杂粉丝字幕/卡拉 OK 特效的唯一实用方案，但与 YACut 原生 `.yafx`/HDR 管线需隔离为独立渲染源 |
| **7c. 软字幕流封包（Soft Subtitles）** | **复用现有 FFmpeg `libavformat`/`libavcodec`** | ✅ `mov_text`/`srt`/`ass` | ✅ 同左 | ✅ 同左 | ⏳ 同左 | ⏳ 同左 | ⏳ 同左 | 动态链接 **LGPL v2.1+**（沿用现有 FFmpeg 边界，无 GPL 组件） | — |

### 2.2 推荐技术栈汇总（零 GPL、零 ICU、全 6 端一致）

- **轻量核心组合（一期推荐）**：`FreeType 2 (FTL)` + `HarfBuzz (MIT)` + `SheenBidi (Apache-2.0)` + `libunibreak (zlib)` + 仓库统一集成的 `third_party/thorvg`（`v1.0.0`, MIT）+ 自研 `SRT/VTT/基础ASS` 解析器。
- **体积与合规优势**：无 ICU 数据包膨胀、无 Skia 构建与显存冲突、无任何 GPL/AGPL 依赖、静态链接完全符合商业闭源要求，且在 Windows / macOS / 无头 Linux / 移动端输出**比特级/像素级一致**的字幕画面。
- **渲染路径分阶段建议**：
  - **Phase 1（MVP）**：CPU 排版 + CPU 光栅化（含描边/阴影/底板）→ 预乘 sRGB 上传至现有 GPU 纹理（经 `ColorNormalizeOp` 进线性工作空间与 HDR 参考白缩放）+ 静态字幕整块纹理缓存。实现周期短、三端天然一致、静态字幕每帧开销几乎为零。
  - **Phase 2（动态增强）**：引入 Glyph Atlas 缓存与词级/逐字 Quad 批量提交，支撑高频逐字动效、卡拉 OK 实时扫色与 3D/曲线变形。

---

## 三、字幕格式来源场景、实现策略（自研 vs 用库）与许可矩阵

> **总体判断原则**：
> - **纯文本时间轴格式（SRT / WebVTT / LRC / ASR JSON / 基础 ASS 映射）**：语法清晰、无复杂二进制解码，**优先自研纯 C++20 解析器/序列化器**（零外部依赖、天然适配 Fuzz 模糊测试、可直接映射进 YACut 三段式草稿并享受原生 HDR/ACES/特效管线）。
> - **容器内封流与位图字幕（`mov_text` / PGS / VobSub / DVB / CEA-608·708）**：直接**复用仓库已有的动态链接 FFmpeg（LGPL v2.1+）**，避免重复造轮子与引入额外依赖。
> - **完整复杂 ASS 特效**：仅在需要 100% 兼容动漫字幕组矢量绘图/高级形变特效时，通过可选编译开关引入 **`libass`** 旁路。

### 3.1 主流字幕格式全景矩阵

| 分类 | 字幕格式 | 典型出现 / 来源场景 | 推荐实现方法（自研 vs 用库） | 依赖库与许可状况 | 建议支持阶段 |
| --- | --- | --- | --- | --- | --- |
| **纯文本外部字幕** | **SRT (SubRip, `.srt`)** | 最通用交换格式；PR / DaVinci / 剪映 / YouTube / B站 / Whisper 默认导出；几乎所有剪辑与转录工具的最小公约数 | **自研**纯 C++20 解析器与生成器（处理 UTF-8 BOM、`\r\n`、时间戳、基础 `<b>/<i>/<u>/<font color>` 标签与容错恢复）；导入转为 YACut L2/L1 文本片段 | 自有代码（零依赖）；MKV 软封包复用 FFmpeg（**LGPL v2.1+**） | **Phase 1（必选）** |
| **纯文本外部字幕** | **WebVTT (`.vtt`)** | HTML5 `<track>`、HLS/DASH 流媒体、YouTube/Vimeo、浏览器端转录、WebM 原生软字幕；支持 `<00:00:01.200>` 词级时间戳 | **自研**纯 C++20 解析器与生成器（支持 `WEBVTT` 头、Cue 位置/对齐参数、`NOTE` 注释、基础样式标签与词级时间戳） | 自有代码（零依赖）；WebM 软封包复用 FFmpeg（**LGPL v2.1+**） | **Phase 1（必选）** |
| **样式/特效字幕** | **ASS / SSA (`.ass` / `.ssa`)** | 动漫/番剧字幕组、B站/YouTube 精品双语与花字、Aegisub 工作流、卡拉 OK 歌词特效、MKV 常见内封软字幕 | **双路径分层**：<br>① **一期自研轻量解析映射**：解析 `[Script Info]` / `[V4+ Styles]` / `[Events]`，将字体/字号/颜色/描边/阴影/`\an`/`\pos`/`\k` 卡拉 OK 映射为 YACut 原生草稿与 `TextRenderOp`；<br>② **二期可选用库旁路**：引入 **`libass`** 做独立位图渲染源，100% 还原 `\p1` 矢量绘图、`\t`/`\move`/`\clip` 等完整 ASS 特效 | ① 自有代码；<br>② **`libass` 本体为 ISC（等同 MIT）**，但强依赖 FreeType（FTL）+ HarfBuzz（MIT）+ **FriBidi（LGPL v2.1+，商业闭源须动态链接）**；建议设 `-DYACUT_ENABLE_LIBASS=OFF/ON` 隔离 | **Phase 1（自研映射）**<br>**Phase 2（可选 `libass`）** |
| **AI/结构化词级字幕** | **ASR 词级 JSON**（Whisper / Deepgram / ElevenLabs / 剪映等结构化输出） | **AI Agent 与口播短视频最核心来源**；包含毫秒级 `word` 词级时间戳、说话人分离（`speaker_id`）与置信度 | **自研适配器**：基于仓库已内置的 `nlohmann/json`，映射为 YACut 原生词级字幕轨道，驱动自动断句与卡拉 OK 逐词高亮 | 复用仓库已有 `third_party/nlohmann/json.hpp`（**MIT**，零新增） | **Phase 1（必选）** |
| **歌词同步字幕** | **LRC / Enhanced LRC (`.lrc`)** | 音乐 MV、唱见/翻唱视频、播客歌词同步；Enhanced LRC 支持 `<mm:ss.xx>` 词级时间戳 | **自研**纯 C++20 轻量解析器（按行/词时间戳直接生成 YACut 字幕片段） | 自有代码（零依赖） | **Phase 2（按需）** |
| **广播/OTT 专业字幕** | **TTML / IMSC1 / EBU-TT-D / DFXP (`.ttml` / `.xml`)** | Netflix / Apple TV+ / Disney+ / 欧洲广播联盟（EBU）专业交付；支持 HDR `itts:luminanceGain` 亮度元数据与 CMAF/MP4 `stpp` 封包 | **半自研（XML 解析用库 + 语义映射自研）**：底层用轻量 XML 库解析 DOM，提取 `<p begin end>` 与核心样式映射到内部模型 | **`pugixml`（MIT）** 或 **`expat`（MIT）**，商业闭源静态链接零障碍 | **Phase 2 / 3（专业 OTT 按需）** |
| **容器内封文本流** | **MOV Text / 3GPP Timed Text (`tx3g` / `mov_text`)** | MP4 / MOV 容器标准软字幕轨（QuickTime / iOS / macOS / 常见桌面播放器原生支持开关字幕） | **用库（复用现有 FFmpeg）**：通过 `libavformat` / `libavcodec` 读取解封装文本包或将内部字幕流写入 MP4/MOV 软字幕轨 | 复用现有动态链接 FFmpeg（**LGPL v2.1+**，零新增依赖） | **Phase 1（探测与读取）**<br>**Phase 2（软封包导出）** |
| **广电嵌入式闭路字幕** | **CEA-608 / CEA-708 (Closed Captions)** | 北美广电（ATSC）、电视录像、部分专业摄影机 H.264/HEVC/MPEG-2 视频码流 SEI 载荷中携带的闭路字幕 | **用库（仅走 FFmpeg 侧）**：通过 FFmpeg `AV_FRAME_DATA_A53_CC` / `cc_dec` 读取文本；⚠️ **严禁引入 `CCExtractor`** | FFmpeg 路径为动态链接 **LGPL v2.1+**；⚠️ `CCExtractor` 为 **GPLv2**，商业闭源禁用 | **Phase 3 / 观察性按需** |
| **光盘/广播位图字幕** | **PGS (`.sup` 蓝光) / VobSub (`.idx`/`.sub` DVD) / DVB Subtitle** | 蓝光原盘（MKV/M2TS）、DVD 翻录、数字电视 TS 广播流；**本质是带 Alpha 的位图序列而非文本**，不可改字体/改文案（除非外部 OCR） | **用库（复用现有 FFmpeg）**：通过 `libavcodec`（`pgssub` / `dvdsub` / `dvbsub`）解码出 `AVSubtitleRect` RGBA 位图，作为透明图像层叠加（仅支持硬烧录/透传，不转为可编辑文字） | 复用现有动态链接 FFmpeg（**LGPL v2.1+**，零新增依赖） | **Phase 2（`probe` 识别 + 按需硬烧录）** |

### 3.2 “自研 vs 用库”核心决策总结

1. **为什么 SRT / WebVTT / 基础 ASS / LRC 坚持自研？**
   - 格式本身解析代码量小（各几百行 C++20 即可做到高容错 + Fuzz 加固），免去引入额外第三方库的构建、跨端与许可维护成本。
   - **最大收益在渲染与编辑层**：导入后直接变成 YACut 一等公民（草稿 L2/L1 模型），可以任意改字体、改描边、配关键帧、叠 `.yafx` 特效、自动适配 HDR 参考白，并支持 Agent 通过 `yacut validate` 做字段级校验与修改。
2. **什么时候才用 `libass`？**
   - 当用户明确需要“原汁原味烧录现成复杂 `.ass` 字幕文件（含矢量绘图、逐帧定位动画、复杂特效标签）”且不打算再编辑样式时，再走 `libass` 旁路。
   - 商业闭源构建中，因 `libass` 依赖 `FriBidi`（LGPL v2.1+），务必将 `FriBidi` 动态链接，并通过 CMake 开关 `-DYACUT_ENABLE_LIBASS=OFF/ON` 允许完全剥离。
3. **绝对避坑的 GPL 字幕工具库**：
   - `CCExtractor`（GPLv2）、各类 GPL 字幕 OCR/转换库均**不得**链接进核心引擎。

### 3.3 字幕导出模式（硬烧录 / 软封包 / 旁挂）与配置归属

#### 三种导出形态

| 导出模式 | 本质 | 典型适用场景 | 容器与样式说明 |
| --- | --- | --- | --- |
| **硬烧录（`burn_in`，默认主路径）** | 走 `RenderPlan` 文本算子，随视频帧合成、走 HDR/ACES 色彩管理后编码进画面像素 | 短视频（抖音/小红书/TikTok/B站）、口播词级高亮、花字/描边/底板/关键帧动画/`.yafx` 特效 | 100% 还原字体、排版与动效，全平台观感完全一致；成片后不可开关 |
| **容器软字幕（`soft_mux`）** | 不绘制进视频帧，经 `ffmpeg/muxer` 写入容器独立字幕流 | 多语言影视/课程（观众可开关/切换中英日）、保留无字干净画面、本地播放器（VLC/QuickTime/IINA） | 强依赖容器与播放器：<br>- **MP4 / MOV**（`mov_text`）：仅基础文本/颜色，不支持内嵌自定义字体与复杂动效<br>- **MKV**（`subrip` / `ass`）：支持多轨与字体附件，但依赖播放器渲染<br>- **WebM**（`webvtt`）：基础样式 |
| **旁挂外置文件（`sidecar`，可与前两者组合）** | 导出成片的同时，伴随输出同名 `.srt` / `.vtt` / `.ass` 文件 | 上传 YouTube / B站平台原生 CC 字幕、翻译校对、检索归档 | 可自由组合（如 `none + sidecar` 导出无字干净成片 + `.srt`，或 `burn_in + sidecar`） |

#### 配置归属原则：“内容角色”放草稿，“交付方式”放导出层

为了保证**同一份草稿（`draft.json`）无需修改即可反复导出不同交付物**（如抖音硬字版、YouTube 干净画面+SRT 版、MKV 多语言软字幕版），配置按两层划分：

1. **草稿层（`Draft` L2）——仅声明内容角色，不绑定导出模式**：
   - **普通文本/花字（位于视频/图文轨的 `ClipKind::text`）**：属于画面构图的一部分，永远随视频帧渲染，不受字幕导出开关影响。
   - **字幕轨（`TrackKind::subtitle`，可带 `language` 标签如 `zh-Hans` / `en`）**：代表可切换、可烧录、可导出文本流的对话/解说字幕，受导出层策略控制。
2. **导出层（`Export Preset` → `ExportConfig` → `yacut export` CLI 逐级覆写）——决定本次交付形态**：
   - **C++ API 契约**：在 [`exporter.hpp`](../src/yacut/editor/exporter.hpp) 的 `ExportConfig` 中，与 `container`、`video`、`audio` 并列新增 `ExportSubtitleOptions subtitle{}`：

```cpp
enum class SubtitleExportMode : std::uint8_t {
  burn_in = 0,   // 默认：渲染进视频帧（完整字体/排版/动效/HDR 参考白）
  soft_mux,      // 写入容器独立字幕流（MP4 mov_text / MKV srt·ass / WebM webvtt）
  none,          // 不导出字幕轨（输出干净画面 Clean Feed，仍可叠加 sidecar）
};

enum class SubtitleSoftCodec : std::uint8_t {
  auto_select = 0,  // 按容器自动选择：mp4/mov->mov_text, mkv->subrip, webm->webvtt
  mov_text,
  subrip,
  ass,
  webvtt,
};

enum class SubtitleSidecarFormat : std::uint8_t {
  none = 0,
  srt,
  vtt,
  ass,
};

struct ExportSubtitleOptions {
  SubtitleExportMode mode = SubtitleExportMode::burn_in;
  SubtitleSoftCodec soft_codec = SubtitleSoftCodec::auto_select;
  // 与 mode 正交，可自由叠加（如 none + srt 输出无字干净成片+外置字幕，或 burn_in + srt）。
  SubtitleSidecarFormat sidecar_format = SubtitleSidecarFormat::none;
  // 空列表表示全部字幕轨；非空时仅导出指定 track_id（多语言并存时可筛选主轨）。
  std::vector<std::string> track_ids;
};
```

   - **Export Preset 默认值**：[`presets.hpp`](../src/yacut/editor/presets.hpp) 中的各档 Export Preset 可携带默认 `ExportSubtitleOptions`（例如短视频 Preset 默认 `burn_in`，专业母版/归档 Preset 可选 `none` 或 `soft_mux`）。
   - **CLI 参数覆写（`yacut export`）**：
     - `--subtitles burn|soft|none`（覆写 `subtitle.mode`，默认沿用 Preset / `burn`）
     - `--subtitle-codec auto|mov_text|srt|ass|vtt`（覆写 `subtitle.soft_codec`，仅 `soft` 生效）
     - `--subtitle-sidecar none|srt|vtt|ass`（覆写 `subtitle.sidecar_format`）
     - `--subtitle-tracks <id1,id2>`（覆写 `subtitle.track_ids`）
   - **Preflight 一致性校验（`validate_preset_compatibility()`）**：
     - 纯音频导出（`video.enabled == false`）时禁止 `burn_in` / `soft_mux`（允许 `none + sidecar`）；
     - 容器与软字幕编码不兼容时（如 `mp4` 指定 `webvtt`，或 `webm` 指定 `mov_text`/`ass`）直接报错阻断；
     - `burn_in` 模式下若存在多条同时间重叠的字幕轨且未通过 `track_ids` 过滤，输出诊断告警提示。

---

## 四、字体许可与可用性分级表

> **核心法律区分（工程落地必看）**：
> 1. **“视频成片商用（烧录/渲染进视频）”** vs **“字体软件再分发（打包进 App/CLI/SDK 安装包或镜像）”** 是两个不同层级的授权行为！
> 2. 很多国内厂商“免费商用字体”**允许用户自己下载后用于商业视频**，但**禁止第三方软件/SDK 将字体文件打包随软件分发**。因此，**只有标准开源字体（A 类）适合内置进 `yacut-cli` 发行包**。

### 表 A：标准开源自由许可字体（✅ 推荐内置/随 `yacut-cli` 商业闭源打包分发）

> **OFL-1.1（SIL Open Font License 1.1）关键条款**：免费商用、允许随免费或商业闭源软件免费打包分发与嵌入、允许子集化与衍生修改；**义务**：(1) 不得将字体文件本身单独售卖；(2) 分发时必须附带原始版权声明与 `OFL.txt`；(3) 修改后不得沿用保留字体名称（RFN）。  
> **Apache-2.0 关键条款**：免费商用、允许打包分发与修改；**义务**：保留版权声明、Apache-2.0 许可文本及 `NOTICE` 文件。

| 字体名称 | 覆盖语言与字重 | 许可证 | 可否随软件打包分发 | 可否商业视频/无头服务端使用 | 适用场景与备注 |
| --- | --- | --- | --- | --- | --- |
| **思源黑体 / Noto Sans CJK (Source Han Sans)** | 简/繁/日/韩全覆盖，7 字重（含可变字体） | **OFL-1.1** | ✅ 可以 | ✅ 可以 | **首选默认内置中文字体**；现代无衬线，清晰度极高；全集体积较大，发行包可按需裁剪（如先内置 SC Regular + Bold） |
| **思源宋体 / Noto Serif CJK (Source Han Serif)** | 简/繁/日/韩全覆盖，7 字重 | **OFL-1.1** | ✅ 可以 | ✅ 可以 | 纪录片、电影感、文艺/历史类字幕首选 |
| **霞鹜文楷（LXGW WenKai）** | 简/繁/日，3 字重（含 GB/屏幕阅读版） | **OFL-1.1** | ✅ 可以 | ✅ 可以 | Vlog、知识科普、人文解说极受欢迎的开源楷体 |
| **得意黑（Smiley Sans）** | 简/繁/拉丁，斜体美术黑体 | **OFL-1.1** | ✅ 可以 | ✅ 可以 | 短视频花字、综艺/高能标题极受欢迎 |
| **更纱黑体（Sarasa Gothic）** | CJK + 等宽编程，多字重 | **OFL-1.1** | ✅ 可以 | ✅ 可以 | 技术教程、代码录屏、CLI 演示视频首选 |
| **Inter** | 拉丁/西里尔/希腊，全字重 + Variable | **OFL-1.1** | ✅ 可以 | ✅ 可以 | 现代英文/数字 UI 与字幕主力 |
| **Roboto** | 拉丁/西里尔/希腊，多字重 | **Apache-2.0** | ✅ 可以 | ✅ 可以 | 经典西文无衬线，数字清晰 |
| **JetBrains Mono / Fira Code** | 拉丁/编程连字，多字重 | **OFL-1.1** | ✅ 可以 | ✅ 可以 | 代码与终端字幕 |
| **Montserrat / Lato / Open Sans / Oswald** | 拉丁，多字重 | **OFL-1.1** | ✅ 可以 | ✅ 可以 | 英文短视频/YouTube 标题与正文高频字体 |
| **Noto Color Emoji** | 全量 Unicode Emoji（CBDT / COLRv1） | **OFL-1.1** | ✅ 可以 | ✅ 可以 | **跨平台彩色 Emoji 唯一推荐内置兜底**，替代专有的 Apple/Segoe Emoji |
| **Twemoji** | 全量 Unicode Emoji（SVG/PNG） | **CC-BY 4.0**（图形） | ✅ 可以（需显式署名） | ✅ 可以（需署名） | 扁平风格 Emoji；注意 CC-BY 4.0 署名要求不如 OFL 省心，优先 Noto Color Emoji |

---

### 表 B：厂商“免费商用”但专有许可受限字体（🟡 仅建议用户自行下载并在草稿外部引用，不建议内置打包）

> **风险提示**：此类字体在国内视频创作圈非常受欢迎，用户自己从官网下载用于商业视频通常是免费的，但大多采用**厂商自定义专有协议（非 OFL）**，普遍包含“**禁止第三方软件/平台二次分发、禁止嵌入 SDK、禁止修改字体文件**”等条款，因此**不应内置进 `yacut-cli` 安装包或开源仓库**。

| 字体名称 | 版权方 | 许可类型与真实状况 | 视频成片商用 | 随 `yacut-cli` 打包再分发 | 工程处理建议 |
| --- | --- | --- | --- | --- | --- |
| **阿里巴巴普惠体（2.0 / 3.0）** | 阿里巴巴 | **专有免费商用协议**（非 OFL）；允许个人与企业免费商用，但限制再分发与修改 | ✅ 允许 | ❌ **不建议/禁止未经授权再分发** | 用户自行下载后通过 L3 `assets` 路径外部加载 |
| **HarmonyOS Sans（鸿蒙黑体）** | 华为 | **华为专有协议**；允许免费商用，但禁止未授权二次分发、篡改或独立嵌入非华为 SDK | ✅ 允许 | ❌ **不建议打包** | 同上，仅支持外部路径引用 |
| **MiSans（小米）/ OPPO Sans / vivo Sans / 荣耀 Sans** | 各手机厂商 | **厂商专有免费商用协议**；条款各异，但多明确限制“不得修改字形、不得作为软件内嵌库转授权分发” | ✅ 允许（以官网最新版为准） | ❌ **不建议打包** | 同上，仅支持外部路径引用 |
| **站酷免费商用系列**（高端黑/酷黑/快乐体/文艺体/庆科黄油体等） | 站酷/原作者 | **部分为“免费商用声明”而非标准 OFL**；成片商用通常免费，但软件内嵌再分发权不明确 | ✅ 通常允许 | ⚠️ **需逐款核验原协议，默认不打包** | 优先用表 A 的 OFL 字体替代内置 |
| **方正 4 款基础免费字体**（方正黑体/书宋/仿宋/楷体） | 北大方正 | **免费商业发布需官网登记授权**；且明确**禁止软件内嵌/随软件再分发** | 🟡 需先登记授权 | ❌ **严禁打包** | 仅允许用户持自有授权外部加载 |
| **字魂 / 优设标题黑等国内个人免费商用体** | 各字库/社区 | 多为声明式免费商用，缺乏标准开源许可文本，偶有版本迭代收紧风险 | 🟡 需保留当时声明截图 | ❌ **不建议打包** | 外部引用，不进发行包 |

---

### 表 C：常用受欢迎但无免费商用授权 / 高版权风险字体（❌ 严禁打包，商用与无头迁移高频雷区）

> **高频踩坑说明**：这些字体几乎是每台 Windows / macOS 电脑上最常见、设计师和剪辑师最顺手选用的字体，但**系统自带 ≠ 可免费商业发布，更 ≠ 可跨平台拷贝或打包进软件**。

| 字体名称 | 版权方 | 真实许可状况 | 主要风险点 | 推荐开源替代（表 A） |
| --- | --- | --- | --- | --- |
| **微软雅黑（Microsoft YaHei）** | 北大方正（委托微软） | **仅含 Windows 系统显示使用权**；商业发布（商业视频/广告/封面）及软件内嵌均需另购方正授权 | 国内版权维权最高频雷区之一；严禁拷贝 `.ttc` 到 Linux 无头渲染节点 | **思源黑体（Noto Sans CJK）** |
| **苹方（PingFang SC/TC/HK）** | 威锋数位 / Apple | **Apple 专有许可**；仅限 Apple 设备 OS 内使用，严禁提取文件跨平台或随软件分发 | 跨平台到 Windows/Linux 必缺字；提取 `.ttc` 属违约侵权 | **思源黑体（Noto Sans CJK）** |
| **San Francisco（SF Pro / SF Mono）** | Apple | **Apple 专有许可**；严格限定用于 Apple 平台应用 UI 界面与原型设计，禁止用于商业视频字幕发行与跨平台打包 | 明确限制用途，禁止外部商业发行 | **Inter** / **Roboto** |
| **中易系列（SimSun 宋体 / SimHei 黑体 / KaiTi 楷体 / FangSong 仿宋）** | 北京中易 | Windows 预装授权，版权归中易；商业发布与软件内嵌存在版权风险，且严禁跨平台复制字体文件 | Linux 无头容器无此字体，复制过去构成侵权 | **思源宋体** / **思源黑体** / **霞鹜文楷** |
| **华文系列（STHeiti / STSong / STKaiti / STFangsong）** | 常州华文 | 随 macOS / MS Office 附带，**不含外部商业发布与第三方软件内嵌授权** | 误以为 macOS 自带即可随意商用 | **思源系列** / **霞鹜文楷** |
| **Arial / Times New Roman / Segoe UI / Calibri / Consolas** | Monotype / Microsoft | 专有商业字体，仅限对应 OS/Office 授权范围，**禁止随软件打包或拷贝至 Linux 容器** | 服务端/Docker 渲染直接拷贝 Windows 字体目录属侵权 | **Inter** / **Roboto** / **Liberation Sans (OFL)** / **JetBrains Mono** |
| **Helvetica / Helvetica Neue / Futura / Gotham / DIN** | Monotype / Linotype / Hoefler&Co | 纯商业收费字体，按席位、App 分发量或服务器核心数计费，价格昂贵 | 极高商业诉讼风险 | **Inter** / **Roboto** / **Montserrat** |
| **方正字库（除 4 款登记款外）、汉仪（Hanyi）、华康（DynaFont）、造字工房、蒙纳（Monotype）、文鼎商业版** | 各商业字库厂商 | **纯商业收费字库**，商用视频、自媒体盈利号、App/CLI 内嵌均须购买对应授权 | 国内短视频/软件维权极严 | 视风格选用 **思源 / 霞鹜文楷 / 得意黑** |
| **Apple Color Emoji / Segoe UI Emoji** | Apple / Microsoft | OS 专有版权，严禁提取 `.ttf`/`.ttc` 跨平台打包分发 | 跨平台渲染不一致且提取文件侵权 | **Noto Color Emoji（OFL-1.1）** |

---

## 五、工程合规落地策略（针对 `yacut-cli`）

1. **发行包内置“最小合规字体集”**：
   - 默认仅打包 **OFL-1.1** 字体（建议：`Noto Sans CJK SC` 常规+粗体 作为中文兜底 + `Inter` 作为西文兜底 + `Noto Color Emoji` 作为 Emoji 兜底），并在安装包 `share/licenses/fonts/` 目录完整附带各字体 `OFL.txt` 与版权声明。
   - 若追求极小 CLI 二进制体积，可将字体包设为独立可下载资源包或可选 CMake 打包项。
2. **草稿资产自包含与外部字体挂载**：
   - 草稿 L3 `assets` 允许用户显式指向本地自有授权字体文件（`.ttf`/`.otf`/`.ttc`），引擎只负责加载与渲染，授权责任清晰归属素材提供方。
   - 推荐工作流（尤其 Agent-Native 与跨机 CI/云端无头渲染）始终在草稿内显式指定字体文件，避免隐式依赖宿主机系统字体导致排版漂移。
3. **`yacut validate` 静态合规与可移植性检查**：
   - 当草稿仅填写了字体族名（如 `"Microsoft YaHei"` / `"PingFang SC"` / `"Arial"`）而未绑定工程内字体文件时，`validate` 输出结构化告警（`font_not_bundled` / `font_license_warning`），提示跨平台跑版风险与潜在商业版权风险，并给出表 A 的开源替代建议。

---

## 六、Phase 1A 落地状态（`feat/subtitle-and-font`）

- **字幕编解码模块（`src/yacut/text/`，`yacut::text`）**：纯 C++20 零第三方头泄漏实现 SRT / WebVTT / 基础 ASS / ASR 词级 JSON 解析与序列化、格式探测（`detect_subtitle_format`）及词级自动断句（`wrap_words_to_cues`）。
- **三段式草稿与字体合规校验（`src/yacut/draft/`）**：扩展 L3 `AssetKind::font`/`subtitle`、L2 `TrackKind::subtitle`/`ClipKind::text`、L1 `TextStyleParams`（含 RFC 7396 Merge Patch 热更），并落地 §5.3 字体可移植性与商用许可静态校验（`font_not_bundled` / `font_license_warning` + 表 A 开源替代建议）。
- **导出层、软字幕封包与 CLI（`hal` / `ffmpeg` / `editor` / `apps/yacut_cli`）**：新增 `ExportSubtitleOptions`（`burn_in` / `soft_mux` / `none` + 正交 `sidecar_format` + `track_ids`）、`validate_preset_compatibility()` 预检规则、FFmpeg 软字幕流封包（MP4/MOV `mov_text`、MKV `subrip`/`ass`/`webvtt`、WebM `webvtt`）、原子旁挂 `.srt`/`.vtt`/`.ass` 写出，以及 `yacut export` 的 `--subtitles` / `--subtitle-codec` / `--subtitle-sidecar` / `--subtitle-tracks` 参数。
- **下一步（Phase 1B）**：接入 `FreeType 2 + HarfBuzz + SheenBidi + libunibreak` 与 `TextRenderOp`，打通 `SubtitleExportMode::burn_in` 视频帧硬烧录与 HDR 参考白合成（Phase 1A 中对含活跃字幕轨的 `burn_in` 返回 `ErrorCode::unsupported_format`，无字幕轨草稿保持零变更）。
