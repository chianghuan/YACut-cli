# YACut.CLI 字幕与字体能力架构设计、平台选型与许可合规矩阵

> **状态**：Phase 1A 与 Phase 1B 已落地并合入 `master`（原开发分支 `feat/subtitle-font-phase1b`）  
> **基准日期**：2026-12-22  
> **许可评估口径**：沿用仓库当前 **AGPL-3.0-or-later + 商业闭源双许可**（见 [`LICENSE-COMMERCIAL.md`](../LICENSE-COMMERCIAL.md) 与 [`media_format_support_matrix.md`](media_format_support_matrix.md)）。核心渲染底座要求商业闭源构建（`-DYACUT_ALLOW_GPL_CODECS=OFF`）**零 GPL 污染**、静态链接优先选用 MIT / BSD / Apache-2.0 / FTL / zlib / ISC 许可库；LGPL 库若引入须严格动态链接或置为可选构建开关。  
> **免责声明**：本文中的软件与字体许可汇总基于各项目公开协议的工程合规梳理，不构成正式法律意见；商业发行前仍应由法务对照对应版本原始 `LICENSE` 文件做最终核验。

---

## 一、总体模块划分

结合 `yacut-cli` 现有分层（`core` / `draft` 三段式不可变模型 / `RenderPlan` / `effect` `.yafx` / `hal` Metal·Vulkan·CPU / `apps/yacut_cli`），字幕与字体能力划分为 **7 个大模块**：

```mermaid
flowchart TB
    M7["7. 字幕 I/O 与 Agent-Native CLI\nSRT/VTT/ASS 解析 · 软字幕封包 · 命令行闭环"]
    M4["4. 草稿数据模型与时间线接入\nL3 字体资产 · L2 文本片段 · L1 热更样式与校验"]
    M6["6. 文字动效与词级时间驱动\n入出场/逐字动效 · 卡拉OK词级高亮 · 联动 .yafx"]
    M5["5. 渲染管线集成与缓存\nRenderPlan 算子 · 静态纹理/Atlas 缓存 · HDR 色彩"]
    M3["3. 字形光栅化与样式合成\nBitmap/SDF/轮廓 · 多级描边/阴影/底板 · Emoji"]
    M2["2. 文本塑形与排版引擎\nBiDi/分段 · Shaping · CJK 断行 · 几何包围盒"]
    M1["1. 字体资产与管理\n加载/系统发现 · Fallback 链 · 确定性快照"]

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
| **1. 字体资产与管理** | `src/yacut/text/` + `src/yacut/platform/` | 工程随附字体加载（Phase 1B 支持 `.ttf`/`.otf`/`.ttc`/`.otc`/`.woff`，`.woff2` 延后至 Phase 2）、内置兜底字体、可选 OS 系统字体发现、Family/Weight/Variable Font 匹配、多级 Fallback 链（中英/CJK/Emoji/生僻字）、线程安全不可变快照 | 参照 `EffectPackageRegistry` 的 `clone_snapshot()` 模式，支撑 `retarget` / `clone()` 并发安全 |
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
| **3a. 字形光栅化与轮廓提取** | **FreeType 2** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **FTL**（商业闭源合规）；Phase 1B 支持灰度/轮廓 Path/Variable Font/COLRv0·v1（CBDT PNG 与 OT-SVG 延后至 Phase 2） | **Skia**（BSD-3，体量过大且与现有 Metal/Vulkan/ACES 管线冲突）；OS 原生光栅化（跨端像素不一致） |
| **3b. 2D 矢量样式合成（描边/渐变/圆角底板/COLR/9-Slice）** | **自研/复用仓库内置 ThorVG** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **MIT**（仓库统一集成 `third_party/thorvg` `v1.0.0` 用于 SVG/Lottie/COLR 矢量合成，零新增外部重依赖；OT-SVG 延后至 Phase 2） | **Cairo**（LGPL v2.1 / MPL-1.1，偏重）；**Skia**（BSD-3，过重）；GPU MSDF 路径可选 **msdfgen**（MIT） |
| **3c. 彩色 Emoji 渲染** | **Phase 1B：FreeType（COLRv0/v1）+ ThorVG**<br>**Phase 2：扩展 CBDT PNG + OT-SVG** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | **FTL + MIT**（Phase 1B 统一内置 **Noto Color Emoji COLRv1 矢量 TTF**，OFL-1.1，零新增解码依赖） | 系统 Emoji 渲染（Apple/Segoe）存在版权与跨端视觉差异，不适合无头一致渲染 |
| **5. GPU 合成与 HDR 色彩** | **复用 YACut 现有 Metal / Vulkan / CPU Renderer** | ✅ Vulkan + CPU | ✅ Metal + CPU | ✅ Vulkan + CPU | ✅ Metal + CPU | ⏳ Vulkan + CPU | ⏳ Vulkan + CPU | 自有代码（与 `RGBA16F` / `bt2020_hdr` / `aces_cg` 原生贯通） | — |
| **7a. SRT / WebVTT 解析与生成** | **自研纯 C++20 模块** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | 自有代码（零依赖、易做 Fuzz 模糊测试） | 无须引入第三方库 |
| **7b. ASS / SSA 支持** | **一期：自研解析映射至内部模型**<br>**二期可选：`libass` 旁路** | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | ✅ 一致 | 自研零风险；**`libass` 本体为 ISC（等同 MIT）**，但强依赖 **FriBidi（LGPL v2.1+）**，商业闭源引入时须动态链接 FriBidi 并设 `-DYACUT_ENABLE_LIBASS=OFF/ON` 开关 | `libass` 是完整兼容复杂粉丝字幕/卡拉 OK 特效的唯一实用方案，但与 YACut 原生 `.yafx`/HDR 管线需隔离为独立渲染源 |
| **7c. 软字幕流封包（Soft Subtitles）** | **复用现有 FFmpeg `libavformat`/`libavcodec`** | ✅ `mov_text`/`srt`/`ass` | ✅ 同左 | ✅ 同左 | ✅ 同左 | ⏳ 同左 | ⏳ 同左 | 动态链接 **LGPL v2.1+**（沿用现有 FFmpeg 边界，无 GPL 组件） | — |

### 2.2 推荐技术栈汇总（零 GPL、零 ICU、全 6 端一致）

- **轻量核心组合（一期推荐）**：`FreeType 2 (FTL)` + `HarfBuzz (MIT)` + `SheenBidi (Apache-2.0)` + `libunibreak (zlib)` + 仓库统一集成的 `third_party/thorvg`（`v1.0.0`, MIT）+ 自研 `SRT/VTT/基础ASS` 解析器。
- **体积与合规优势**：无 ICU 数据包膨胀、无 Skia 构建与显存冲突、无任何 GPL/AGPL 依赖、静态链接完全符合商业闭源要求，且在 Windows / macOS / 无头 Linux / 移动端输出**比特级/像素级一致**的字幕画面。
- **渲染路径分阶段建议**：
  - **Phase 1B（MVP 硬烧录）**：CPU 排版 + CPU 4-Pass 样式光栅化 → 输出 **Straight-Alpha `BGRA8`/`RGBA8`（sRGB8 + 线性 Alpha，内部预乘合成后在输出端单次解预乘）**，供阶段 1 `ColorNormalizeOp` 与阶段 2 Post-ODT 终端 Sink 直接做线性化与色域/亮度映射（杜绝双重预乘与非线性 EOTF 暗边 Halo），配合静态字幕整块纹理缓存。实现周期短、三端天然一致、静态字幕每帧开销几乎为零。
  - **Phase 2（动态增强）**：引入 GPU Glyph Atlas 缓存与词级/逐字 Instanced Quad 批量提交，支撑高频逐字动效、卡拉 OK 实时扫色与 3D/曲线变形。

### 2.3 字体能力边界、线程安全与确定性契约（Phase 1B）

1. **内建三方能力对齐（Phase 1B 零新增依赖）**：
   - **支持字体格式**：`.ttf`、`.otf`、`.ttc`/`.otc`、`.woff`（复用 FreeType `ftgzip`）。仓库内置 `ftoption.h` 默认关闭 `FT_CONFIG_OPTION_USE_BROTLI`，因此 **Phase 1B 不支持 `.woff2`**，`draft_validator` 遇到 `.woff2` 必须返回 `ErrorCode::unsupported_format`（`UNSUPPORTED_FONT_FORMAT`）；`.woff2` 延后至 Phase 2 引入 MIT `brotli` 后开放。
   - **彩色 Emoji 统一路径**：Phase 1B 标准化采用 **COLRv0/v1**（配合 `Noto Color Emoji` COLRv1 矢量 TTF，OFL-1.1），通过 `FT_Get_Color_Glyph_Paint` / `FT_Get_Color_Glyph_Layer` 经仓库内置 `third_party/thorvg`（`v1.0.0`, MIT）矢量合成。**CBDT/CBLC PNG**（`FT_CONFIG_OPTION_USE_PNG` 已关闭）与 **OT-SVG**（`FT_CONFIG_OPTION_SVG` / `svg.c` 已关闭）明确延后至 Phase 2（升级路径：CBDT/sbix PNG 可复用 ThorVG 内置 `tvgLodePng.cpp` 或引入 `libpng`；OT-SVG 启用 `FT_CONFIG_OPTION_SVG` 并通过 `SVG_RendererHooks` 桥接 `yacut_thorvg`）。
2. **线程安全 `FontRegistry` 与 FreeType 确定性配置**：
   - **不可变内存快照**：`FontRegistry::clone_snapshot()` 持有不可变堆内存缓冲（`std::shared_ptr<const std::vector<uint8_t>>`，单字体上限 `64–128 MiB`），规避 `FT_New_Face` 文件句柄占用/Windows 文件锁及 `mmap` 的 `SIGBUS` 风险。
   - **HarfBuzz 塑形（无锁且天然 Unhinted）**：通过 `hb_blob_create(..., HB_MEMORY_MODE_READONLY)` 构造不可变 `hb_face_t` / `hb_font_t`，并**统一使用 `hb_ot_font_set_funcs(hb_font)`**（**禁止**使用非线程安全的 `hb_ft_font_create`）。直接读取 OpenType 表既保证在 `clip_io_exec` 多工作线程间完全无锁并发，又天然以设计单位（Design Units）浮点度量输出无 Hinting 的跨分辨率一致排版。
   - **FreeType 光栅化/轮廓提取（线程局部隔离）**：每个工作线程维护独立的 `thread_local FT_Library` 与 `thread_local` LRU `FT_Face` 缓存（键为 `(font_id, face_index)`，通过 `FT_New_Memory_Face` 打开），光栅化与轮廓加载**始终传入 `FT_LOAD_NO_HINTING`**。
   - **确定性与构建裁剪**：在 `third_party/freetype/config/freetype/config/ftoption.h` 中取消定义 `FT_CONFIG_OPTION_ENVIRONMENT_PROPERTIES`（阻断宿主机 `FREETYPE_PROPERTIES` 环境变量引发的渲染漂移），并关闭无用的 `FT_CONFIG_OPTION_USE_LZW`、`FT_CONFIG_OPTION_MAC_FONTS` 与 `TT_CONFIG_OPTION_BDF`。
3. **字体解析、集合、可变字体、合成样式与系统发现**：
   - **`.ttc`/`.otc` 字体集合**：加载时枚举全部子字面（`face_index = -1` 获取总数 → 遍历 `0..num_faces-1`），按 `(family, weight, italic, lang/script)` 建索引，并在 L3 `DraftAsset` 支持可选 `face_index`（默认 `0`）。
   - **可变字体（Variable Fonts）**：将 `font_weight`→`wght`、`italic`→`ital`/`slnt`、`font_size`→`opsz` 钳位至对应轴合法区间，并强制**双端同步**：将完全一致的设计轴坐标同时下发给 `hb_font_set_variations()` 与 `FT_Set_Var_Design_Coordinates()`。
   - **合成粗体 / 斜体（Synthetic Bold / Italic）**：无真实粗体/斜体字面或可变轴时，在**描边扩张之前**对轮廓执行 `FT_Outline_Embolden`（并在排版期同步补偿 advance 宽度）与确定性斜切变换（`~12°` / `0.2125` 倾角）。
   - **逐字素簇 Fallback 链**：按 UAX #29 字素簇粒度解析字体（绝不拆散 Emoji ZWJ/肤色修饰/组合变音符号），尊重变体选择符 `U+FE0E`（文本样式）/ `U+FE0F`（彩色 Emoji 样式）。优先级：`span.font_asset_id` → `clip`/`track` `font_asset_id` → `font_family` → 按 Script 感知的内置兜底字体（Latin → CJK → Emoji）→ `.notdef`（GID 0）+ `missing_glyph` 诊断告警。
   - **系统字体发现开关**：提供 `FontDiscoveryMode::bundled_only`（无头/CI 默认，严格确定性）与 `FontDiscoveryMode::system_fallback`（Linux 目录扫描覆盖 `~/.local/share/fonts`、`/usr/local/share/fonts`、`/usr/share/fonts`，配合仅读头部的元数据缓存）。
   - **Phase 2 竖排（`vertical_rl`）前置契约**：需具备 UAX #50 竖排字符朝向（`U`/`R`）、`HB_DIRECTION_TTB` + OpenType `vert`/`vrt2` 特性，以及在 `!FT_HAS_VERTICAL` 字体上的合成竖排步进兜底。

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
| **容器内封文本流** | **MOV Text / 3GPP Timed Text (`tx3g` / `mov_text`)** | MP4 / MOV 容器标准软字幕轨（QuickTime / iOS / macOS / 常见桌面播放器原生支持开关字幕） | **用库（复用现有 FFmpeg）**：通过 `libavformat` / `libavcodec` 读取解封装文本包或将内部字幕流写入 MP4/MOV 软字幕轨 | 复用现有动态链接 FFmpeg（**LGPL v2.1+**，零新增依赖） | **Phase 1A（基础软封包已落地）**<br>**Phase 1B（`styl` 样式、clear packet、重叠拆分）** |
| **广电嵌入式闭路字幕** | **CEA-608 / CEA-708 (Closed Captions)** | 北美广电（ATSC）、电视录像、部分专业摄影机 H.264/HEVC/MPEG-2 视频码流 SEI 载荷中携带的闭路字幕 | **用库（仅走 FFmpeg 侧）**：通过 FFmpeg `AV_FRAME_DATA_A53_CC` / `cc_dec` 读取文本；⚠️ **严禁引入 `CCExtractor`** | FFmpeg 路径为动态链接 **LGPL v2.1+**；⚠️ `CCExtractor` 为 **GPLv2**，商业闭源禁用 | **Phase 3 / 观察性按需** |
| **光盘/广播位图字幕** | **PGS (`.sup` 蓝光) / VobSub (`.idx`/`.sub` DVD) / DVB Subtitle** | 蓝光原盘（MKV/M2TS）、DVD 翻录、数字电视 TS 广播流；**本质是带 Alpha 的位图序列而非文本**，不可改字体/改文案（除非外部 OCR） | **用库（复用现有 FFmpeg）**：通过 `libavcodec`（`pgssub` / `dvdsub` / `dvbsub`）解码出 `AVSubtitleRect` RGBA 位图，作为透明图像层叠加（仅支持硬烧录/透传，不转为可编辑文字） | 复用现有动态链接 FFmpeg（**LGPL v2.1+**，零新增依赖） | **Phase 2（`probe` 识别 + 按需硬烧录）** |

#### 3.1.1 字幕编解码器边界与容错契约

1. **字符编码契约**：
   - 内部与输出统一采用 **UTF-8**（默认无 BOM，支持 `SubtitleSerializeOptions::emit_bom` 可选写出）。
   - 输入解码（`subtitle_codec_internal`）自动剥离 UTF-8 BOM（`EF BB BF`），识别 **UTF-16 LE（`FF FE`）** 与 **UTF-16 BE（`FE FF`）** BOM 并带严格代理对校验转码为 UTF-8。
   - 非法 UTF-8 序列（过长编码、截断尾字节、`> U+10FFFF`、UTF-8 编码代理项 `U+D800..U+DFFF`）：`fault_tolerant == false` 时返回 `ErrorCode::invalid_argument`；`fault_tolerant == true` 时按 **WHATWG maximal-subpart** 规则替换为 `U+FFFD` 并输出告警（避免 `serialize_asr_json` 触发 `nlohmann::json::dump()` 异常）。无 BOM 的历史编码（GBK / Shift-JIS）不在解析器职责内，需调用方先转 UTF-8。
2. **统一 `end <= start` 与单轨重叠策略**：
   - `parse_srt` / `parse_vtt` / `parse_ass` / `parse_asr_json` 行为一致：`end < start` 在严格模式下报错（`invalid_argument`），容错模式下告警并丢弃；`end == start` 统一告警 `zero_duration_cue` 并丢弃（绝不输出零时长 Cue/Packet）。
   - 单轨内时间重叠的 Cue 在 `SubtitleDocument` 中完整保留并按 `(start, end, original_index)` 稳定排序：`burn_in` 按 `anchor_preset` 垂直堆叠（或遵循显式 `\pos`/layer）；`mov_text`（`tx3g`）在封包期拆分为不重叠的多行数据包（见 §3.3）。
3. **ASS 解析与序列化契约（`parse_ass` / `serialize_ass`）**：
   - 缺省 `[Script Info]` 的 `PlayResX`/`PlayResY` 按 ASS 规范默认为 **`384×288`**（而非 `1920×1080`）；在 `SubtitleDocument` 保留 `ScaledBorderAndShadow`（默认 `yes`）与 `WrapStyle`（`0..3`，默认 `0`）。
   - `parse_ass_text` 在应用行内覆写标签前先继承基础 `SubtitleStyle`，支持 `\r[style]`、`\b0`/`\b1`/`\b<weight>`（如 `\b700`）、`\fn`、`\fs`；映射 `\N` → `\n`、`\n` 遵循 `WrapStyle`、`\h` → 不换行空格 `U+00A0`（非 ASCII 空格）。
   - `escape_ass_text` / `serialize_ass` 转义字面 `{`、`}`、`\`，写出 `cue.spans[]`，且对 CJK 卡拉 OK（`\k`）词组使用脚本感知间距（不盲插 ASCII 空格）。
4. **WebVTT 与 SRT 往返契约**：
   - `parse_vtt` 保留整数 `line:-1`/`line:0`、`size:`、`vertical:`、`region:` 及带逗号对齐的 `position`/`line`；反转义 HTML/VTT 实体（`&amp;`、`&lt;`、`&gt;`、`&nbsp;`、`&lrm;`、`&rlm;`）；保留未知 `<...>` 字面文本。
   - `serialize_vtt` 写出 `cue.spans[]`，在 `emit_word_timestamps == true` 时保留 `<v Speaker>`，并对 Cue 正文中的 `-->`（`--&gt;`）与 `\n\n` 做转义。
   - `serialize_srt` 对 `strikeout` span 写出 `<s>...</s>`。
5. **ASR JSON 与 `wrap_words_to_cues` 契约**：
   - `read_speaker` 同时兼容字符串（`"SPEAKER_00"`）与整数（`0` → `"0"`，Deepgram/pyannote）说话人 ID。
   - `parse_asr_json` 当 `segments[]` 含 `words[]` 且超出 `max_chars_per_cue` / `max_cue_duration` 或发生说话人切换时，统一经 `wrap_words_to_cues` 重新断句。
   - 共享 `needs_space_between(prev, next)` 遵循 Unicode Script 感知规则：CJK/假名/谚文/泰/老挝/高棉/缅甸文不自动插空格；拉丁文（含重音拉丁如 `café`+`au`）、西里尔、希腊、阿拉伯、希伯来与数字之间按需插空格（标点抑制除外），移除 `subtitle_asr_json.cpp` 中的无条件空格拼接。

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
  // Phase 2（仅 MKV 软封包生效，默认关闭）：是否将字体附件嵌入容器，受 §5.4 许可边界约束。
  bool embed_fonts = false;
};
```

   - **Export Preset 默认值**：[`presets.hpp`](../src/yacut/editor/presets.hpp) 中的各档 Export Preset 可携带默认 `ExportSubtitleOptions`（短视频 Preset 默认 `burn_in`；**ProRes 母版/代理及透明通道 Preset（`preserve_alpha == true`）默认 `SubtitleExportMode::none`**，确保输出干净母版且不与 Phase 1A/带字幕草稿冲突）。
   - **CLI 参数覆写（`yacut export`）**：
     - `--subtitles burn|soft|none`（覆写 `subtitle.mode`，默认沿用 Preset / `burn`）
     - `--subtitle-codec auto|mov_text|srt|ass|vtt`（覆写 `subtitle.soft_codec`，仅 `soft` 生效）
     - `--subtitle-sidecar none|srt|vtt|ass`（覆写 `subtitle.sidecar_format`）
     - `--subtitle-tracks <id1,id2>`（覆写 `subtitle.track_ids`）
   - **Preflight 一致性校验（`validate_preset_compatibility()`）**：
     - 纯音频导出（`video.enabled == false`）时禁止 `burn_in` / `soft_mux`（允许 `none + sidecar`）；
     - 容器与软字幕编码不兼容时（如 `mp4` 指定 `webvtt`，或 `webm` 指定 `mov_text`/`ass`）直接报错阻断；
     - `subtitle.track_ids` 中若包含草稿不存在的轨道 ID，直接返回错误 `UNKNOWN_SUBTITLE_TRACK_ID`；
     - `burn_in` 模式下针对**实际生效的已选轨道集合**检测时间重叠（只要已选集合中 `>= 2` 条轨重叠即输出诊断告警，无论 `track_ids` 是否为空）；
     - 当 `mode != soft_mux` 却显式设置了 `soft_codec != auto_select` 时输出告警提示。

#### 导出封包、旁挂去重与时间同步细则

1. **ASS `PlayRes` 导出缩放**：`prepare_subtitle_export` 严禁在不做坐标缩放的情况下直接用画布分辨率覆盖外部 `.ass` 的 `play_res_x/y`。对于 ASS 软封包/旁挂透传应保留源 `play_res_x/y`；若需归一化至画布空间，必须同步等比缩放 `font_size`、`outline_width`、`shadow_depth`、`margin_l/r/v` 与 `\pos(x,y)`。
2. **`export_in` / `export_out` 区间裁剪同步裁剪 `cue.words[]`**：将 Cue 钳位到 `[export_in, export_out)` 并平移 `-export_in` 时，同步剔除区间外的 `cue.words[]`，并将保留词的时间戳 `start`/`end` 钳位并平移 `-export_in`。
3. **多轨 `sidecar` 大小写不敏感去重**：单轨输出 `<stem>.<ext>`；多轨以清洗后的 `language`（非空时）或 `track_id` 作为后缀 token，在**大小写不敏感（`ascii_lower`）**的 `used_names` 集合中判重（防止 Windows/macOS 下 `en` vs `EN`、`sub/1` vs `sub:1` 或 `language="en"` 与 `track_id="en"` 互相覆盖），冲突时依次追加 `_2`、`_3`…。
4. **多语言软封包元数据、Disposition 与容器约束**：
   - `hal::SubtitleStreamParams` 扩展 `bool is_forced = false`、`bool is_hearing_impaired = false`（映射至 `AV_DISPOSITION_DEFAULT` / `FORCED` / `HEARING_IMPAIRED`）及 `std::string bcp47_language`。
   - `to_mux_language_tag` 补齐完整 ISO-639-1 → ISO-639-2/T 映射表（约 184 项，含 `nl→nld`、`pl→pol`、`tr→tur`、`uk→ukr`、`id→ind`）供 MP4 `mdhd` 使用；MKV 同步写入完整 `LanguageBCP47`（如 `zh-Hans`/`zh-Hant`）与去歧义流 `title`。
   - **容器演进**：
     - **MP4/MOV `mov_text`**：Phase 1B 在 `kDefaultMovTextExtradata` 中按画布尺寸填入 `defaultTextBox`，为富文本 span 生成 `styl` atom，在 Cue 间隙写入 `0x00 0x00` 清屏包，并将单轨重叠 Cue 切分为不重叠的多行包；
     - **MKV `ass` / WebM `webvtt`**：Phase 1B 在数据包载荷中完整保留 `\an`/`\pos`/`\k`/`spans`（ASS）与 Cue 设置/`<v>`/`spans`（WebVTT）；
     - **MKV 字体附件（`AVMEDIA_TYPE_ATTACHMENT`）**：归属 **Phase 2**，默认关闭（`embed_fonts = false`），受 §5.4 许可边界强制校验。
5. **变速与非整数帧率同步**：所有字幕时间戳均以**时间线媒体时间**（纳秒 / 精确有理秒，绝不使用丢帧 SMPTE Timecode）存储与换算，确保 `24000/1001`、`30000/1001`、`60000/1001` 帧率下零 `1.001×` 漂移（软封包走 `av_rescale_q(ns, {1, 1e9}, stream_tb)`，`burn_in` 按精确帧 PTS 查询）。视频片段的 `speed`/`reversed` **不**隐式拉伸独立的 `TrackKind::subtitle`；外部字幕轨通过 L2 显式 `offset_ms` 与 `source_in_ms` 做时间对齐。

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
| **Noto Color Emoji** | 全量 Unicode Emoji（Phase 1B 采用 **COLRv1 矢量 TTF**；CBDT 位图延后至 Phase 2） | **OFL-1.1** | ✅ 可以 | ✅ 可以 | **跨平台彩色 Emoji 唯一推荐内置兜底**，替代专有的 Apple/Segoe Emoji |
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

### 5.1 发行包内置“最小合规字体集”与体积预算

- 默认仅打包 **OFL-1.1** 字体，总预算控制在 **压缩 `<= 15–20 MB` / 未压缩 `<= 25 MB`**：
  - **`Inter`**（Variable TTF，约 `0.8 MB`）：西文/数字主力兜底；
  - **`Noto Color Emoji`（COLRv1 矢量 TTF，约 `2.5 MB`）**：因内建 FreeType 已关闭 `FT_CONFIG_OPTION_USE_PNG` 与 `FT_CONFIG_OPTION_SVG`，Phase 1B **强制采用 COLRv1 矢量版本**（取代约 `11 MB` 的 CBDT PNG 版本）；
  - **`Noto Sans CJK SC`**（常规 + 粗体，或裁剪子集）：中文兜底。⚠️ **OFL-1.1 保留字体名称（RFN）红线**：凡经子集化或修改的字体，**必须重命名以避开原保留字体名**，并在安装包 `share/licenses/fonts/` 目录完整附带各字体 `OFL.txt` 与版权声明。
- 提供构建开关 `-DYACUT_BUNDLE_FONTS=ON/OFF`：精简/无头发行版可通过 `YACUT_FONT_PACK_DIR` 或 `--font-dir` 挂载外置字体包，且默认启用 `FontDiscoveryMode::bundled_only`。

### 5.2 草稿资产自包含与外部字体挂载

- 草稿 L3 `assets` 允许用户显式指向本地自有授权字体文件（Phase 1B 支持 `.ttf`/`.otf`/`.ttc`/`.otc`/`.woff`；`.woff2` 延后至 Phase 2），引擎只负责加载与渲染，授权责任清晰归属素材提供方。
- 推荐工作流（尤其 Agent-Native 与跨机 CI/云端无头渲染）始终在草稿内显式指定字体文件，避免隐式依赖宿主机系统字体导致排版漂移。

### 5.3 `yacut validate` 静态合规与可移植性检查

- **名称规范化与漏报修复**：
  - 查表前统一规范化 `font_family`（转小写、去除 `-`/`_`/多余空格、剥离字重/风格/PostScript 后缀 `regular|bold|italic|oblique|medium|semibold|light|thin|black|mt|psmt|sc|tc|hk`）。
  - 扩充表 C 高风险匹配集：新增 `futura`、`gotham`、`din`、`hiragino sans gb`、`dengxian`/`等线`、`yu gothic`、`meiryo`、`malgun gothic`，以及商用字库前缀（`方正`/`fz`、`汉仪`/`hy`、`华康`/`df`/`dynafont`、`造字工房`、`文鼎`）。
  - 新增表 B 匹配集（`alibaba puhuiti`/`阿里巴巴普惠体`、`harmonyos sans`、`misans`、`oppo sans`、`vivo sans`、`honor sans`、`zcool`/`站酷*`），输出独立诊断码 `font_redistribution_restricted`（提示用户自行下载商用可，禁止随软件打包或嵌入 MKV）。
  - 除检查 L2/L1 `font_family` 外，同步检查 L3 `assets[id].font_family` 与 `assets[id].path` 文件名主干（如 `msyh.ttc`、`pingfang.ttc`、`simsun.ttc`、`arial.ttf`）。
- **误报修复**：
  - 对通用族别名（`sans-serif`、`serif`、`monospace`、`system-ui`、`emoji`、`sans`）**不**触发 `font_not_bundled`；
  - 当草稿已绑定 L3 字体文件（`has_font_asset == true`）且该资产显式声明 `"license_ack": true`（用户确认已持有效商业授权）时，抑制 `font_license_warning`。

### 5.4 MKV 字体附件嵌入的法律与技术边界（Phase 2）

将 `.ttf`/`.otf` 写入 MKV 附件轨在法律上属于**字体软件再分发**，子集化属于**修改**。该能力归属 Phase 2 且默认关闭（`embed_fonts = false`，仅限 MKV），启用时必须强制通过三重闸门：
1. **TrueType `OS/2.fsType` 位掩码校验**：遇到 `0x0002`（Restricted License）或 `0x0200`（Bitmap Embedding Only）直接拒绝并返回 `FONT_EMBEDDING_RESTRICTED`；遇到 `0x0100`（No Subsetting）禁止执行字体子集化。
2. **表 B / 表 C 阻断**：默认阻断表 B/C 字体嵌入，除非显式传入 `--allow-unverified-font-embed` 或 L3 资产声明 `license_ack: true`（同时记录审计告警）。
3. **OFL-1.1 合规**：嵌入时附带许可声明元数据；若执行子集化，必须同步重命名 Family/PostScript 名称以符合 RFN 条款。

---

## 六、Phase 1A 落地状态与 Phase 1B 运行时统一

### 6.1 Phase 1A 已完成能力（`feat/subtitle-and-font`）

- **字幕编解码模块（`src/yacut/text/`，`yacut::text`）**：纯 C++20 零第三方头泄漏实现 SRT / WebVTT / 基础 ASS / ASR 词级 JSON 解析与序列化、格式探测（`detect_subtitle_format`）及词级自动断句（`wrap_words_to_cues`）。
- **三段式草稿与字体合规校验（`src/yacut/draft/`）**：扩展 L3 `AssetKind::font`/`subtitle`、L2 `TrackKind::subtitle`/`ClipKind::text`、L1 `TextStyleParams`（含 RFC 7396 Merge Patch 热更），并落地 §5.3 基础字体可移植性与商用许可静态校验。
- **导出层、软字幕封包与 CLI（`hal` / `ffmpeg` / `editor` / `apps/yacut_cli`）**：新增 `ExportSubtitleOptions`（`burn_in` / `soft_mux` / `none` + 正交 `sidecar_format` + `track_ids`）、`validate_preset_compatibility()` 预检规则、FFmpeg 软字幕流封包（MP4/MOV `mov_text`、MKV `subrip`/`ass`/`webvtt`、WebM `webvtt`）、原子旁挂 `.srt`/`.vtt`/`.ass` 写出，以及 `yacut export` 字幕 CLI 参数。
- **Phase 1A 已知限制（Caveats）**：
  1. `compile_draft()`（`draft_compiler.cpp`）当前会静默跳过位于 `TrackKind::video` 上的 `ClipKind::text`；
  2. `YACutEditor::update_params()` 尚未将字幕轨 L1 样式/文案热更传播至 `VideoPipeline` 与 `YACutGrabber`；
  3. `EditorContent::duration` 尚未计入 `subtitle_tracks`（及文字片段）时长，纯字幕草稿无法直接通过导出激活校验；
  4. 含活跃字幕轨的 `SubtitleExportMode::burn_in` 当前返回 `ErrorCode::unsupported_format`（无字幕轨草稿保持零变更）。

### 6.2 Phase 1B 运行时快照统一契约

- **不可变字幕时间线快照**：以 `SequenceSpec` 引用的不可变 `std::shared_ptr<const SubtitleTimelineSnapshot>` 替代有损的 `EditorContent::subtitle_tracks`（`SubtitleClipEntry`），完整保留 L2 Cue、`words[]`、`spans[]`、外部轨道元数据及 `default`/`forced`/`sdh` 标志。
- **L1 原子热更通道**：将 L1 热更的 `AnimatedTextStyleParams` / `TextStyleParams` 与 `SubtitlePositionParams` 存入 `EffectParams`（经 `EffectParamsVersion` 原子发布），使 `YACutEditor::update_params()` 以零 L2 重建开销同步刷新 `VideoPipeline` 与 `YACutGrabber`。
- **总时长对齐**：修正 `EditorContent::duration = max(timeline.duration(), max_text_clip_end, max_subtitle_cue_end)`，确保纯文字或纯字幕草稿顺利通过 `YACutExporter::activate()`。

### 6.3 Phase 1B 落地与多端实机验证状态（`feat/subtitle-font-phase1b`）

截至 2026-12-22，Phase 1B 核心能力与门禁已全部在 `feat/subtitle-font-phase1b` 落地并通过验证：

- **底层构建与合规**：已静态引入 `FreeType 2.14.3`（FTL，移除 `GPLv2.TXT`，关闭 `FT_CONFIG_OPTION_ENVIRONMENT_PROPERTIES` 等死宏）、`HarfBuzz 15.2.0`（Old MIT）、`SheenBidi v3.1.0`（Apache-2.0）、`libunibreak 8.0.1`（Zlib），同步补齐 `generate-notices.py`、`Packaging.cmake`、`verify-license.py`、`README.md` 与 `LICENSE-COMMERCIAL.md` 署名；
- **字体、排版与 4-Pass 光栅化引擎（`src/yacut/text/`）**：落地 `utf_utils`、`FontRegistry`（零 UI-IO + `prewarm_pool` 异步加载 + Single-Flight + 无锁 `hb_ot_font_set_funcs`）、`TextLayoutEngine`（BiDi/UAX #14/#29/可变字体双端同步/对称 `max_line_w` 对齐）、`TextAnimator`（SplitMix64 + `karaoke_sweep`）与 4-Pass `TextRasterizer`（COLRv0/v1 `ThorVG` + 字节加权 LRU 缓存）；
- **两段式渲染与 `burn_in` 解锁**：落地 `LayerSizingMode::native_size`、`TextRenderOp`（含 `kMaxSpanEffectOutlets = 16` Multi-Outlet 与 `EffectManifest::bounds_padding`）、Post-ODT `SubtitleOverlayDesc`（Vulkan `readback.comp`/`present.frag` + Metal `mf_export_to_*`/`mf_present_fs` + CPU + `YACutGrabber` + `YACutExporter`）、线性显示光 PQ/HLG/scRGB/EDR/SDR 与 `preserve_alpha` 混合；
- **多端实机验证与质量门禁**：
  - **Windows MSYS2 GCC (`build/host`, `-Werror`)**：全量 CTest **10/10 通过**（`yacut_unit_tests` **795/795**、`text_engine_test` 6/6、`font_infra_smoke_test` 4/4、6 个 `fuzz_*` 语料回归）；
  - **Windows MSVC 商业构建 (`build/windows-msvc`, `GPL=0`, `/WX`)**：`yacut.dll` 0 警告，`TextSubtitle` 2/2、`Subtitle` 24/24、`RenderPlan` 22/22、`text_engine_test` 6/6、`font_infra_smoke_test` 4/4 通过；
  - **WSL2 Ubuntu-24.04 Linux 无头构建 (`build/wsl-linux`, GCC 13.3.0, `GPL=0`, `-fvisibility=hidden`)**：全部文本/字幕/引擎单测与无头 CLI `burn_in` 导出通过，`readelf -d` 确认 `libyacut.so` 零 `libglib`/`libgraphite2`/`libfribidi`/`libfontconfig` 直接依赖；
  - **质量与合规门禁**：`jscpd` **0 新增克隆**（0.06% 行重复），巨型源码已拆至 `<= 679L`（新增文件均 `<= 450L`），`verify-license.py --flavor commercial` 全量通过；
- **跨平台示例测试草稿（`tests/data/drafts/23–28`）**：配套开源 `DejaVuSans*.ttf`（`tests/data/fonts/`）、`sample-en.srt` 与固定 `GOP=60` 的 `BigBuckBunny*.mp4`，涵盖富文本 `spans[]` + 旋转 `native_size`（`23`）、`Layer 1` 文字穿插画中画（`24`）、Post-ODT 字幕轨与多句覆写（`25`）、局部区间 `text_neon_fire.yafx`（`start: 11, end: 15`）与整段 `retro_prism.yafx` 叠加 + 片段级关键帧动画（`y`/`scale`/`rotation`/`opacity`）与 `.yafx` 参数关键帧 + 外置 `.srt`（[`26-preview-text-yafx-and-subtitle-720p.json`](../tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json)）、阿拉伯语 RTL + LTR 混排（`27`）及 Post-ODT 字幕局部 `spans[]` 胶囊高亮（`28`）。
- **渲染与预览稳定性/性能优化（2026-12-22 落地）**：
  - `src/yacut/text/text_rasterizer.cpp`：全流程统一 `DirtyRect` 非零包围盒 + 3-Pass Kovesi 滑动窗口 $O(W\cdot H)$ 阴影 Box Blur + 整数定点混合与 256 项 `unpremul_lut`；`text_layout.cpp` 为 `span_capsules` 增加水平内边距并外推紧邻非空白标点。
  - `src/yacut/hal/renderer.cpp`：将 `IGpuContext::readback` 从头文件 `renderer.hpp` 收口至独立 `.cpp`，统一与 `composite_subtitle_overlay_bgra_cpu` 共享 `hal::blend_subtitle_overlay_cpu`，采用局部矩形 + `SdrTransferLuts` 查表消除逐像素 `std::pow`。
  - `src/yacut/platform/vulkan/`：Windows 预览走 `VideoSurface::present_with_subtitle` 零拷贝直通；`VulkanSwapchain` 缓存 `last_subtitle` 并通过 `retired_planes` 延迟回收消除切句 `vkDeviceWaitIdle`，`represent_overlay()` 在 `WM_SIZE` 时自动重算 `aspect_fit` 目标矩形。

---

## 七、文字素材与字幕轨的两段式渲染架构（RenderPlan 组织定稿）

为避免字幕被全局调色 / ACES 2.0 ODT 改色，同时允许轨道文字像画中画一样在任意 `layer` 自由穿插，引擎明确区分两条不同阶段的渲染路径：

| 维度 | 轨道文字素材（`ClipKind::text` on `TrackKind::video`） | 字幕轨（`TrackKind::subtitle`） |
| --- | --- | --- |
| **定位与层级** | 场景内视觉素材，可在**任意 `layer`**（支持放在画中画下方、两层画面之间、人物抠像背后） | 最终成片之上的独立叠加层，**永远位于所有画面、调节层与全局调色/ODT 之后的最顶层** |
| **色彩管线位置** | 进 `TextRenderOp`（输出 Straight-Alpha `BGRA8`/`RGBA8` sRGB8 + 线性 A）→ `ColorNormalizeOp`（跳过 YUV 解码与元数据 `rotation_cw`，置 `max_output_width = max_output_height = 0` 绕过降采样预算；执行 `srgb_to_linear(RGB)` → 目标工作色域/IDT 矩阵（含 `aces_cg` AP1 D60）→ 仅 `working_hdr_passthrough` 开启时乘 `luminance_scale = reference_white_nits / 203.0` → 乘 Alpha 预乘入 `RGBA16F`）→ `EffectOp`/`TransitionOp` → `CompositorOp` | 走 **Post-ODT Terminal Sink 融合叠加（显示参考空间）**：`RenderPlan` 仍终结于 `CompositorOp`（**不**新增虚构的 `ODT` 或 `SubtitleOverlayOp` 算子节点），而是将可选 `SubtitleOverlayDesc` 传入全部 5 条终端 Sink，在视频 ODT 之后、TPDF 抖动/YUV 打包之前于**线性显示光（Display Light）**下混合，严格保真 `#RRGGBB` 颜色与 `reference_white_nits`（默认 203 nits） |
| **旋转职责分工** | `ColorNormalizeOp` 仅处理源视频元数据朝向纠偏（文字 `rotation_cw=0` 自动跳过）；用户草稿设置的任意角度旋转/缩放/位移/镜像由 `CompositorOp` 的 `LayerTransform` 统一处理 | 字幕轨不参与画面间转场与场景调色；支持安全区定位、对齐与轻量词级高亮 |
| **导出开关** | 属于画面本身，Clean Feed 永远包含 | 受 `ExportSubtitleOptions` 控制（`burn_in` 开启 Post-ODT 叠加；`soft_mux` / `none` 跳过，同一 `EditorContent` 零重建） |

```mermaid
flowchart LR
  subgraph Scene["阶段 1：场景合成 DAG（WorkingColorSpace，RenderPlan 终结于 CompositorOp）"]
    V1["ClipDecodeOp / ImageLoadOp\n(底层视频 · layer 0)"] --> CN1["ColorNormalizeOp"]
    T1["TextRenderOp\n(Straight sRGB8+A · layer 1)"] --> CN2["ColorNormalizeOp\n(sRGB→Working Gamut/IDT→Premul)"]
    V2["ClipDecodeOp / ImageLoadOp\n(前景画中画 · layer 2)"] --> CN3["ColorNormalizeOp"]
    CN1 --> COMP["CompositorOp (按 layer: V1 → Text → V2)"]
    CN2 --> EF["EffectOp / TransitionOp (可选)"] --> COMP
    CN3 --> COMP
  end

  SUB["SubtitleRasterizer (CPU 排版光栅化 + LRU 缓存)\n产出可选 SubtitleOverlayDesc (Straight sRGB8+A + Rect + ref_white_nits)"]

  subgraph Sinks["阶段 2：5 条终端 Sink（融合 Video ODT + Post-ODT 线性显示光字幕叠加 + Dither/Pack）"]
    S1["1. Vulkan Direct Preview\n(present.frag · ODT后 / ICC LUT前)"]
    S2["2. Metal Direct Preview\n(mf_present_fs / pso_{hdr,sdr}_overlay)"]
    S3["3. Non-Passthrough Readback\n(ReadbackPresenterAdapter → IGpuContext::readback)"]
    S4["4. Zero-Copy HW Export\n(readback.comp / mf_export · rb_encode_rgb后 / Dither+YUV前)"]
    S5["5. CPU/Readback Export & YACutGrabber\n(含 inspect-video 及 !same_size resample后)"]
  end

  COMP --> S1
  COMP --> S2
  COMP --> S3
  COMP --> S4
  COMP --> S5
  SUB -.->|"SubtitleOverlayDesc"| S1
  SUB -.->|"SubtitleOverlayDesc"| S2
  SUB -.->|"SubtitleOverlayDesc"| S3
  SUB -.->|"SubtitleOverlayDesc"| S4
  SUB -.->|"SubtitleOverlayDesc"| S5
```

### 7.1 Post-ODT 终端 Sink 接入契约（5 路径融合）

`RenderPlan` 终结于 `CompositorOp`（工作线性空间），不额外引入 `ODT` 或 `SubtitleOverlayOp` 节点。引擎在最终呈现/回读/编码边界统一传入可选的 `SubtitleOverlayDesc`（Straight-Alpha sRGB8+A GPU/CPU 纹理 + 目标放置矩形 + `reference_white_nits`）：

1. **Vulkan Direct Preview（`present.frag` / `VulkanSwapchain`）**：在 `present.frag` 内完成视频 ODT 之后、Windows ICC `display_lut` 之前采样混合字幕；**严禁**对 PQ `A2B10G10R10_UNORM` 交换链启用硬件混合。
2. **Metal Direct Preview（`mf_present_fs` / `MetalLayerPresenter`）**：在 `mf_present_fs` 中融合叠加，或在 `MetalLayerPresenter` 新增带混合的 `pso_hdr_overlay` / `pso_sdr_overlay` PSO。
3. **Non-Passthrough Preview Readback（`ReadbackPresenterAdapter`）**：将 `SubtitleOverlayDesc` 透传至 `IGpuContext::readback()`。
4. **Zero-Copy HW Export（`VideoCommitter` → `export_platform_buffer()`）**：在 Vulkan `readback.comp` 与 Metal `mf_export_to_{nv12,p010,p210}_tex` 中，于 **`rb_encode_rgb()` 之后、TPDF 抖动与 YUV 4:2:0/4:2:2 打包之前**完成字幕叠加。
5. **CPU / Readback Export 与 `YACutGrabber`**：将 `SubtitleOverlayDesc` 接入 `YACutGrabber`（打通 `inspect-video` 视觉自检）、CPU 回读导出（`same_size && cpu_buffer`），以及 `!same_size` 导出路径中 **`resample_bgra_frame()` 之后**的目标分辨率 `target_w × target_h` 画面。

### 7.2 显示光（Display-Light）线性混合、透明通道与空帧公式

CPU 光栅化器内部完成 4-Pass 预乘合成后，在输出端单次解预乘为 **Straight-Alpha `BGRA8`/`RGBA8`（sRGB8 + 线性 Alpha）**。令 `C_lin709 = srgb_to_linear(S_srgb)`、`A = S_a`，Post-ODT 混合一律在**线性显示光**下执行：

- **PQ（ST.2084）**：`V_nits = pq_to_nits(V_pq)`；`S_nits = (M_709_to_2020 * C_lin709) * ref_white_nits`；`Out = nits_to_pq(S_nits * A + V_nits * (1 - A))` → 10-bit TPDF 抖动 → YUV。
- **HLG（BT.2100）**：`V_nits = hlg_rgb_to_nits(V_hlg)`（标称峰值 1000 nits，`γ = 1.2`）；`S_nits = (M_709_to_2020 * C_lin709) * min(ref_white_nits, 1000.0)`；`Out = nits_to_hlg_rgb(S_nits * A + V_nits * (1 - A))`。
- **Vulkan scRGB（`RGBA16F`，`1.0 == 80 nits`）**：线性硬件预乘混合（`ONE, ONE_MINUS_SRC_ALPHA`），`S_scrgb = C_lin709 * (ref_white_nits / 80.0)`（移除硬编码 `203/80`）。
- **macOS Metal EDR（`RGBA16F`，`1.0 == 203 nits`）**：线性硬件预乘混合，`S_edr = (M_709_to_layer_prim * C_lin709) * (ref_white_nits / 203.0)`。
- **SDR（sRGB / BT.709）**：`V_lin = EOTF_dst(V_odt)`；`Out = OETF_dst(C_dst * A + V_lin * (1 - A))`。
- **透明通道保留（`preserve_alpha` / `unpremultiply != 0`）**：线性光下 Straight-Alpha Porter-Duff `source_over`：`Out_a = S_a + V_a * (1 - S_a)`；`Out_rgb = (Out_a > 1e-5) ? (S_lin * S_a + V_lin * V_a * (1 - S_a)) / Out_a : vec3(0)`。
- **视频空帧 / 间隙帧（Gap Frames）**：即使当前时刻无活跃视频片段（`Exporter` / `YACutGrabber` 的 `black_pool` `cpu_buffer`、`PreviewSink` 的 `no_material` 空帧），Post-ODT 字幕叠加仍**必须**执行。

### 7.3 引擎核心接入清单（`core::Clip`、求值器守卫与 L1 热更）

- **`core::Clip` 媒体类型与求值器守卫**：在 `core::Clip` 增加 `ClipMediaKind { video, image, text }`（或 `bool is_text = false`）；`PlanCompiler::compile_clip()` 为文字片段发射 `TextRenderOp`；在 `VideoPipeline::compile()`、`scan_prewarm_window()`、`position_sources()`、`reset_local()` 及解码会话重绑路径上增加 `!clip.is_text` 守卫，避免对无视频源路径的文字片段触发文件存在性报错或解码器分配。
- **L1 原子热更与 `find_effect_owner_clip()`**：`EffectParams` 持有 `AnimatedTextStyleParams`（经 `EffectParamsVersion` 原子发布），`CachedRenderPlanBuilder::apply_effect_params()` 原地刷新 `TextRenderOp`；扩展 `find_effect_owner_clip()` 识别 `TextRenderOp`（并穿透内部子 `CompositorOp`）。`span.effects[]` 拓扑声明（出口数与特效绑定）归属 L2（或变更时递增 `SequenceSpecSnapshot`）。

---

## 八、画面几何、排版参数与富文本局部样式（`spans[]`）契约

### 8.1 几何尺寸模型：`LayerSizingMode::native_size` 与精确变换矩阵

- 现有 `fit_transform_matrix()` 用于视频/图片等比撑满画布；文字纹理**不可**走等比撑满，否则 2 个字与 20 个字会被缩放到完全不同的视觉字号。
- **逻辑画布 vs 物理画布解耦**：在 `SequenceSpec` 与 `TextRenderOp` 上同时维护不可变的草稿逻辑画布 `logical_canvas_w/h` 与物理渲染画布 `canvas_w/h`（防止 `preview_scale < 1.0` 降分预览或导出分辨率覆写破坏 `raster_scale`）：
  - **`canvas_scale` 与 `fill_mode`**：`aspect_fit` 取 `min(canvas_w / logical_canvas_w, canvas_h / logical_canvas_h)`，`aspect_fill` 取 `max(...)`。
  - **高分导出原生矢量光栅化**：`exporter.cpp` 允许上采样 `render_resolution_override`（如 1080p → 4K）使阶段 1 文字直接在目标物理分辨率光栅化；阶段 2 字幕在 `resample_bgra_frame()` 之后按 `raster_scale = min(target_w / logical_canvas_w, target_h / logical_canvas_h)` 光栅化。
  - **放大锐度分桶（`zoom_bucket`）**：`raster_scale = canvas_scale * zoom_bucket`，其中 `zoom_bucket` 为片段峰值 `max(|scale_x|, |scale_y|)` 向上取 2 的幂次桶（`1x / 2x / 4x`），并受 GPU 最大纹理尺寸上限钳位。
  - **位移换算**：`draft_compiler` 以草稿逻辑像素烘焙的 `LayerTransform::translate_x/y` 按 `(canvas_w / logical_canvas_w, canvas_h / logical_canvas_h)` 换算为物理画布偏移 `(tx_scaled, ty_scaled)`。
- **防双重缩放 `native_size` 变换矩阵**：
  - `CompositorLayerDesc` 区分 `LayerSizingMode::fit_canvas`（视频/图片默认）与 `LayerSizingMode::native_size`（文字/贴纸），并携带 `tex_scale = raster_scale / canvas_scale`（等价于物理画布上的逻辑尺寸 `quad_w = src_tex->width / tex_scale`、`quad_h = src_tex->height / tex_scale`）。
  - 锚点基准 `A = (canvas_w * 0.5 + tx_scaled, canvas_h * 0.5 + ty_scaled)`，最终合成矩阵为：
    `M = T(A) * R(theta) * S(flip_x ? -sx : sx, flip_y ? -sy : sy) * T(-anchor_x' * quad_w, -anchor_y' * quad_h)`（其中 `anchor_x'/y'` 为经外扩补偿后的锚点，见 §8.5）。
- **跨分辨率缩放与断行不变性**：
  1. **全逻辑像素参数同乘 `raster_scale`**：`font_size`、`letter_spacing`、`stroke_width`、`shadow_offset_x/y`、`shadow_blur`、`background_radius`、`background_padding_x/y`、`baseline_offset`、`bounds_padding` 与 `animators[].offset_x/y` 统一等比缩放，防止高分导出描边/圆角变细；
  2. **跨分辨率断行不变性**：HarfBuzz 使用线程安全且天然 Unhinted 的 **`hb_ot_font_set_funcs(hb_font)`**，与 `libunibreak` 始终在草稿逻辑画布浮点度量下完成塑形与断行；FreeType 仅在光栅化阶段以 `FT_LOAD_NO_HINTING` 乘以 `raster_scale` 输出，确保 720p / 1080p / 4K 断行位置与行数 100% 严格一致。
- **`BoundsIndex` 与 `hit_test`**：扩展 `BoundsIndex` 通过按 `(clip, style, font_size(pts))` 索引的 CPU 排版缓存解析 `ClipKind::text` 包围盒（而非探测空的 `asset_path`）；`query_clip_bounds` / `hit_test` 基于紧凑逻辑 `content_rect` 返回精准 OBB。

### 8.2 两类实体的定位方式与 L3/L2/L1 Schema 扩展

| 实体 | 定位模型 | 核心参数 |
| --- | --- | --- |
| **轨道文字素材**（`ClipKind::text` on `TrackKind::video`） | **自由画布对象** | 复用 L1 `DraftTransform`（`translate_x/y` 相对画布中心、`scale_x/y`、`rotation_deg`、`anchor_x/y` 相对文字自身包围盒、`flip_x/y`）+ 可选排版框 `box_width`（`0` 不折行，`(0, 1]` 归一化画布宽）与 `box_height` |
| **字幕轨**（`TrackKind::subtitle`） | **九宫格锚点 + 安全区** | L1 轨道级默认（单句可覆写）：`SubtitlePositionParams` 含 `anchor_preset`（默认 `bottom_center`，`bottom_*` 多行向上生长、`top_*` 向下生长）、`margin_x`/`margin_y`（归一化安全边距，默认 `0.08`，自动推导最大换行宽）、`offset_x`/`offset_y`（默认 `0.0`）微调 |

- **L3 `DraftAsset` 扩展**：`kind == "font"` 新增可选 `face_index`（`uint32_t`，默认 `0`，用于 `.ttc`/`.otc`）与 `license_ack`（`bool`，默认 `false`）；校验器允许 `.ttf`/`.otf`/`.ttc`/`.otc`/`.woff`，遇到 `.woff2` 返回 `UNSUPPORTED_FONT_FORMAT`。`DraftTrack::asset_id`（JSON `"asset"`）必须校验为 `AssetKind::subtitle`（否则报错 `ASSET_KIND_MISMATCH`）。**L1 字体热切换红线**：L1 `font_asset`（含片段级与 `spans[]`）仅允许引用已在 L3 `assets{}` 注册的 `AssetKind::font` ID（或内置/系统族名），禁止在 L1 出现裸磁盘路径。
- **L2 `DraftTrack` / `DraftClip` 扩展**：
  - `TrackKind::subtitle` 新增 `default`（`is_default`，`bool`，默认 `false`；若均未设置则 `soft_mux` 默认取轨 0；多轨设为 `true` 时告警 `MULTIPLE_DEFAULT_SUBTITLE_TRACKS`）、`forced`（`bool`，默认 `false`）、`sdh`（`bool`，默认 `false`）、`offset_ms`（`int64_t`，默认 `0`）、`source_in_ms`（`int64_t`，默认 `0`）。
  - **局部特效严格归属 L2 拓扑**：`DraftClipEffect`（位于 L2 `DraftClip::effects[]`）新增可选 UTF-32 码点区间 `[start, end)`（默认空 = 整段特效；非空 = 局部 span 特效）。动态参数与 `bypass` 开关照常走 L1 `params.effects[id]`，彻底保证 L1 热更绝不改变 `RenderPlan` DAG 拓扑与 `SequenceSpecSnapshot`。
- **L1 级联继承（Cascade）与三段式 Canonical 裁剪对齐**：
  - **轨道级 `DraftTrackParams::text_style`**：采用确定值语义 `TextStyleParams`（省略即引擎默认值，与原三段式 Canonical 裁剪完全一致）+ `SubtitlePositionParams subtitle_position{}`。
  - **片段级 `DraftClipParams::text_style` 与 `TextSpan`**：采用稀疏覆写类型 `TextStyleOverride`（字段为 `std::optional<T>`：`nullopt` 表示继承上级，有值表示显式覆写——避免“显式改回引擎默认白色”与“省略以继承轨道黄色”混淆；全 `nullopt` 等价于空覆写，依然完美满足 `DraftParams::set_clip_params()` 的 Canonical 裁剪与 `operator==` 零假 diff）。
  - 最终生效样式按以下优先级逐级合入：
    `引擎默认值 → L1 DraftTrackParams (TextStyleParams) → L2 DraftClip (text / font_asset / font_family) → L1 DraftClipParams (TextStyleOverride) → L1 spans[]（纯样式稀疏覆写，按声明顺序）→ 运行时卡拉 OK 高亮层`。

### 8.3 排版参数体系（L1 `TextStyleParams` 扩展与兼容契约）

- **JSON ↔ C++ 规范字段命名与向后兼容**：
  - **字体资产引用**：规范 JSON 键名为 **`"font_asset"`**（与 Phase 1A `draft_json_text.cpp` / `draft_validator_text.cpp` 保持一致），对应 C++ 成员 `font_asset_id`。反序列化与校验器接受 `"font_asset_id"` 作为弃用别名（若同时出现两者则报错 `CONFLICTING_FONT_ASSET_FIELD`），规范序列化器始终输出 `"font_asset"`。
  - **底板内边距**：C++ `TextStyleParams` 使用 `background_padding_x` / `background_padding_y`（默认 `0.0`）。JSON 读取器兼容历史标量 `"background_padding": v` 并展开为 `(v, v)`（显式 `_x`/`_y` 优先覆盖对应轴），规范序列化器始终输出 `background_padding_x` / `background_padding_y`。
- **完整字段集（对齐 `draft_model.hpp`）**：
  - **字体与字号**：`font_asset`（C++ `font_asset_id`）、`font_family`、`font_size`（画布逻辑像素，支持 `AnimTrack<double>` 关键帧，随导出分辨率自动矢量重光栅化）、`font_weight` (`100..900`)、`italic`、`underline`、`strikethrough`。
  - **段落与断行**：`align`（`left`/`center`/`right`）、`line_height`（默认 `1.2`）、`letter_spacing`（逻辑像素；**行尾不加尾部 `letter_spacing`，阿拉伯语连写草书簇内自动禁用 `letter_spacing`**）、`wrap_mode`（`auto_wrap` / `no_wrap` / 二期 `balanced`）、`max_lines`（`0` 不限）、`overflow`（`visible` / `clip` / `shrink_to_fit`）、`min_font_size`（默认 `8.0` 逻辑像素）、`direction`（`auto` / `ltr` / `rtl`）、`writing_mode`（一期 `horizontal_tb`，二期 `vertical_rl`）、`box_width`/`box_height`（`0.0` 或 `(0, 1]` 归一化，仅 `ClipKind::text`）。
  - **装饰与底板**：`color`、`stroke_color` + `stroke_width`（**外描边半径**，逻辑像素，FreeType 26.6 定点为 `stroke_width * raster_scale * 64`，强制使用 `FT_STROKER_LINEJOIN_ROUND` + `FT_STROKER_LINECAP_ROUND` 防 `A/V/W` 尖刺；纯轮廓 `FT_Stroker` 跳过 COLR/位图 Emoji，可选 Alpha 膨胀兜底）、`shadow_color` + `shadow_offset_x/y` + `shadow_blur`、`background_color` + `background_radius` + `background_padding_x/y` + `background_mode`（`block` / `per_line`）、`reference_white_nits`（HDR 默认 `203.0`）、`spans[]`、`words[]`。
- **`shrink_to_fit` 二分求解契约**：
  - 当 `box_width == 0 && max_lines == 0`（无排版约束）时为 no-op。
  - 在 `[min_font_size / base_size, 1.0]` 上二分搜索 `shrink_factor`（上界为当前帧 `font_size(t)`，下界 `min_font_size = 8.0` 逻辑像素且钳位 `<= font_size(t)`），最多迭代 `10–12` 次（或容差 `0.5` 逻辑像素）；若缩至 `min_font_size` 仍溢出，回退执行 `overflow = clip`。

### 8.4 局部样式（Rich-Text `spans[]`）、`words[]` 与 UTF-32 全链路索引

- **严格 UTF-8 → UTF-32 规范化一致性**：`draft_validator` 与排版引擎共享同一个 `normalize_and_decode_utf32()`，保证 `spans[]` 0-based UTF-32 码点索引与 HarfBuzz `glyph_info.cluster` 1:1 零漂移：
  1. 剥离单个前导 BOM `U+FEFF`；
  2. 将 `\r\n` 与 `\r` 统一规范化为 `\n`；
  3. 严格 UTF-8 标量解码，拒绝过长编码、截断尾字节、`> U+10FFFF` 与 UTF-8 代理项 `U+D800..U+DFFF`（`draft_validator` 报 `INVALID_UTF8` 并拒绝 `U+0000`；运行时排版按 WHATWG maximal-subpart 替换为 `U+FFFD`）；
  4. 执行完全一致的 C0 控制字符过滤。
- **`spans[]` 稀疏合并、运行时钳位与字号优先级**：
  - 区间 `[start, end)` 为 0-based Unicode 标量值半开区间；所有**纯样式**覆写字段均为 `std::optional<T>`（含 `font_asset`/`font_asset_id`、`font_family`、`font_weight`、`italic`、`underline`、`strikethrough`、`font_size`、`font_size_scale`、`color`、`stroke_color`、`stroke_width`、`background_color`、`baseline_offset`；局部 `.yafx` 特效归属 L2 `DraftClip::effects[]` 的可选 `[start, end)`，不放入 L1 `spans[]`），重叠时按声明顺序**逐字段稀疏合并**（仅已设置字段覆写，绝不重置未声明字段）。
  - 运行时强制将 `[start, end)` 钳位至 `[0, codepoint_count]`（防止 L1 `text` 热更缩短文案后越界，丢弃空/反向区间）；若 Span 边界劈裂 UAX #29 字素簇，以该字素簇**首个码点**的解析样式为准。
  - **字号合成公式**：`eff_size = span.font_size.value_or(base_font_size(t)) * span.font_size_scale.value_or(1.0) * shrink_factor`。
- **`words[]` 词级时间戳模型**：`{ text, start_ms, end_ms, start?, end?, confidence?, speaker_id? }`（片段局部毫秒，`0 <= start_ms <= end_ms`，可选 UTF-32 `[start, end)` 区间）。
- **塑形、BiDi 胶囊与分层绘制**：
  - UTF-32 缓冲直接喂给 `SheenBidi`（`SBStringEncodingUTF32`）、`libunibreak`（`*_utf32`）与 `HarfBuzz`（`hb_buffer_add_utf32`）。仅在字体/字号/字重/斜体/字间距/方向/Script 变化时切分 HarfBuzz Run；单纯换颜色/背景/描边不切 Run，保留完整 Kerning 与连字。
  - 同行混排字号按基线（Baseline）对齐，行高取本行最大 `ascent`/`descent`。
  - **BiDi 视觉连续段胶囊与 `background_mode::per_line`**：`span.background_color` 必须按每行内的**连续视觉段（contiguous visual run）**绘制，绝不取逻辑起止点的最小/最大 X；`background_mode::per_line` 跳过空行，并在半透明底板下将垂直内边距钳位至 `<= 0.5 * inter_line_gap`（或以 Alpha 钳位遮罩绘制 Pass 1 底板），防止行间重叠双重混合。
  - 整句 4-Pass 分层绘制（① 底板/高亮胶囊 → ② 阴影 → ③ 外描边 → ④ 字形填充/Emoji + 下划线/删除线），防止相邻字描边遮挡字肉。

### 8.5 视觉特效与局部 Span 特效（L2 `clip.effects[]` + `.yafx` + Multi-Outlet）

- **基础花字 vs 高级动态特效分工**：
  - 字体文件只提供轮廓与几何度量；颜色、外描边、阴影、圆角底板、下划线/删除线均由 `TextRenderOp` 内置实现。
  - **火焰、霓虹发光、金属拉丝、故障风、流光**等动态视觉效果不写死进 `TextStyleParams`，统一复用现有 `.yafx` 动态特效包与 `params.effects[id]` L1 关键帧体系。
- **互斥桶分流（Disjoint Bucket Partitioning）与上限校验**：
  - 整段特效与局部特效统一声明在 **L2 `DraftClip::effects[]`** 中：`DraftClipEffect` 未指定 `[start, end)` 时作用于整段文字，指定 UTF-32 码点区间 `[start, end)` 时作为局部 span 特效（JSON 键名为 `"asset"`，对应 C++ `DraftClipEffect::asset_id`，如 `{ "id": "fx_title_neon", "asset": "fx_neon_fire", "start": 11, "end": 15 }`），两者可在同一 `clip.effects[]` 数组中直接叠加（先经 Multi-Outlet 内部子 `CompositorOp` 合流局部特效，再串联整段 `EffectOp`），参数与 `bypass` 热更统一走 L1 `params.effects[id]`（完整实测示例见 [`tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json`](../tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json)）。
  - 为防止重叠局部特效导致字素被重复绘制，`TextRenderOp` 在单次统一排版后将每个 UAX #29 字素簇分配到**唯一一个**特效链互斥桶：`port 0` = 无局部特效的普通底字 + 共享 `block`/`per_line` 底板；`port 1..k` = 按首次出现顺序排列的各不相同非空局部特效链。
  - **强制校验**：局部特效仅允许 `EffectKind::filter`（拒绝 `transition` / `generator`）；`draft_validator` 与 `RenderPlan` 构建器统一强制 **`kMaxSpanEffectOutlets = 16`**（彻底杜绝 `PortIndex` `uint8_t` 溢出与显存爆炸）。
- **内部子 `CompositorOp` 合流**：
  - 所有端口 `0..k` 共享完全相同的外扩纹理尺寸与坐标原点，各自经 `ColorNormalizeOp`（`max_output_width = max_output_height = 0`）→ 对应 `EffectOp` 链后，在进入 `clip.effects[]`、`TransitionOp` 与主场景 `CompositorOp` **之前**，先经一个**内部子 `CompositorOp`** 合流（原生外扩尺寸、单位变换、显式设置 `CompositorOp::clear_transparent = true` 局部覆写——绝不修改全局 `ctx.runtime.clear_transparent_canvas`），完整保留整段 `opacity`、`blend_mode` 与 4-Pass 层级关系。
- **`EffectManifest::bounds_padding`、锚点补偿与紧凑 `content_rect`**：
  - 扩展 `EffectManifest` schema 新增静态最坏外扩 `bounds_padding: { top, right, bottom, left }`（逻辑像素，默认 `0`，校验 `>= 0` 且单边上限 `<= 2048` 防止 OOM DoS）。
  - 所有外扩（Multi-Outlet 各端口 `bounds_padding` 取 `max`，串联 `clip.effects[]` 取和，再叠加 §9.3 `anim_padding`）统一乘以 `raster_scale` 后应用于所有端口纹理。
  - **锚点补偿公式**：令紧凑逻辑文本包围盒为 `(W, H)`、外扩为 `(pad_l, pad_r, pad_t, pad_b)`，补偿后锚点为：
    `anchor_x' = (pad_l + ax * W) / (W + pad_l + pad_r)`，`anchor_y' = (pad_t + ay * H) / (H + pad_t + pad_b)`。
  - 同步携带紧凑逻辑 `content_rect` 内缩矩形，确保 `LayerCrop`、`query_clip_bounds` 与 `hit_test` 始终作用于真实文字边界而非特效透明留白区。
- **生效边界**：轨道文字素材（`ClipKind::text` on `TrackKind::video`）原生完整支持 `clip.effects[]` 与 `span.effects[]`；字幕轨（`TrackKind::subtitle`）一期聚焦 Post-ODT 保色样式与词级高亮，后续按需在 Post-ODT 阶段开放轻量特效。
- **与片段滤镜的通用性、防崩保护与透明文字兼容约束**：
  - **完全通用**：文字特效与普通视频/图片片段滤镜共用同一套 `.yafx`（`kind: "filter"`）格式与 `EffectOp` 执行器，可双向复用（例如视频滤镜 `retro_prism.yafx` 可直接挂文字，文字外发光包 `text_neon_fire.yafx` 也可挂 PNG/SVG/抠像贴纸，挂普通满屏视频时自动忽略 `bounds_padding`）。
  - **防崩溃保护（已完备）**：运行时由 5 层硬保护兜底——`kind` 单/双输入隔离（拒绝 `transition` 误挂）、SPIR-V/Manifest 静态安全校验及失败自动降级 pass-through、`bounds_padding <= 2048` 与 `max_texture_dim` 防 OOM 钳位、`kMaxSpanEffectOutlets = 16` 端口上限校验、以及无 GPU/缺省参数自动回落。
  - **透明文字防“视觉翻车”规范**：混用普通视频滤镜虽不会崩溃，但面向文字/Span 编写或选用 `.yafx` 时必须遵守 3 条约束：
    1. **禁止硬写 `out_color.a = 1.0`**：否则会把文字周围透明区涂成不透明黑框/杂色块；
    2. **遵守预乘 Alpha（Premultiplied）契约**：对 RGB 做加亮/扫光等增量操作必须乘以 `base.a`，防止透明区出现 `rgb > 0, a = 0`（预乘混合下等价于加法发光雾块）；
    3. **外扩效果需声明 `bounds_padding`**：外发光、火焰、模糊或扭曲类滤镜未声明外扩时会在紧凑包围盒边缘被硬切。
  - **后续轻度校验建议**：可在 `EffectManifest` 扩展可选 `"alpha_aware": true` 元信息，由 `draft_validator` 对“未声明 `alpha_aware` 的滤镜挂至 `text`/`span`”输出非阻塞 Warning（保留通用性，同时防 AI Agent 误挂满屏暗角/噪点滤镜）。

---

## 九、文字动画与逐字 / 逐词动画设计

### 9.1 三层动画模型

| 层级 | 适用场景 | 驱动方式 | 渲染开销 |
| --- | --- | --- | --- |
| **1. 整体动画（Clip-level）** | 整段文字淡入淡出、整体飞入/缩放/旋转、转场 | 直接复用 L1 `DraftTransform`（`x`/`y`/`scale`/`scale_x`/`scale_y`/`rotation`/`anchor_x`/`anchor_y`）+ `opacity` + `crop_*` 的 `AnimTrack<T>` 关键帧、`transitions[]` 与 `.yafx` 参数关键帧（实测示例见 [`26-preview-text-yafx-and-subtitle-720p.json`](../tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json)） | 极低（100% 命中静态 `TextRasterCache`，仅 `CompositorOp` 变矩阵） |
| **2. 单元级序列动画（`animators[]`）** | 逐字/逐词/逐行打字机、上浮淡入、Q 弹砸字、波浪循环、逐字飞散 | 声明式 `TextStyleParams::animators[]`（可叠加多条：入场 + 循环 + 出场） | 低（排版只算 1 次，每帧只算轻量仿射变换） |
| **3. 词级时间驱动（Word-Timed）** | 口播字幕跟读高亮、当前词弹跳、卡拉 OK 平滑扫色 | 由 `local_ts` 直查 `words[i].start_ms .. end_ms` 得出词内进度 `p ∈ [0, 1]` | 低（复用同一套单元渲染底座） |

### 9.2 `animators[]` 核心参数契约与确定性求值公式

- **切分粒度（`unit`）、空白排除与排序空间**：
  - `grapheme`（**UAX #29 字素簇**，逐字默认——防止组合 Emoji 被拆散）；
  - `word`（优先级：① 显式 ASR/字幕 `words[]`，对齐至字素簇边界；② 回退 `libunibreak` UAX #29，注：CJK/泰文无空格场景下按字素/单字切分）；
  - `line`（排版折行）。
  - **空白排除**：纯空白单元（`White_Space`）不计入交错计数 `N` 与 `rank` 分配（保留排版步进宽度，恒等变换）。
  - **排序空间与作用域**：支持 `order_space = logical | visual`（默认 `logical`，确保 RTL `typewriter` 从右向左逐字显现；`visual` 按视觉 X 排序适用于空间波浪）与 `scope = text | line`（默认 `text`）。
- **时间调度、相位钳位与交错公式**：
  - **`in` + `out` 钳位**：若 `in_dur + out_dur > clip_dur`，按比例钳位 `in' = clip_dur * in_dur / (in_dur + out_dur)`、`out' = clip_dur - in'`。
  - **`phase = range`**：显式 `[start_ms, end_ms]` 钳位至 `[0, clip_dur]`（`end_ms <= start_ms` 为 no-op）。
  - **`phase = loop`**：要求 `period_ms > 0`，`raw_u = fmod(max(0, local_ts - delay_ms), period_ms) / period_ms`。
  - **交错时间公式**：设非空白单元数为 `N`（`N <= 1` 守卫：`unit_dur = dur`，`unit_start = 0`），`overlap ∈ [0.0, 1.0]`：
    - `unit_dur = dur / (1.0 + (N - 1) * (1.0 - overlap))`
    - `unit_start(rank) = rank * unit_dur * (1.0 - overlap)`（`rank ∈ [0, N-1]`）
    - `raw_u = clamp((t_phase - unit_start(rank)) / unit_dur, 0.0, 1.0)`，`u = eval_easing(easing, ease, raw_u)`。
  - **缓动限制**：`animators[].easing` 限定为 `{linear, hold, ease_in, ease_out, ease_in_out, bezier}`；`draft_validator` 明确拒绝 `EasingKind::handles`（`anim_track.hpp` 的 `eval_easing()` 不支持）。
  - **确定性 `random` 顺序**：严禁使用跨标准库实现不一致的 `std::mt19937` / `std::uniform_*_distribution` / `std::shuffle`；强制使用 **SplitMix64 + 显式 Fisher-Yates（无偏拒绝采样取模）**，种子为 `uint64_t seed`（缺省为 `clip_id` 确定性哈希或固定 `0`，绝不使用 `std::random_device`）。
- **多条 Animator 叠加运算与 `spans[]` 优先级**：
  - 在每个单元经 `spans[]` 解析后的基础样式之上，按声明顺序叠加所有活跃 Animator：
    - **加性（Additive）**：`offset_x`、`offset_y`、`rotation_deg`、`tracking_offset`；
    - **乘性（Multiplicative）**：`scale_x`、`scale_y`、`opacity`（最终钳位 `[0, 1]`）；
    - **颜色（Color）**：默认在 `ColorInterpMode::linear_rgba`（可选 `oklab`/`hsv`/`srgb`，对齐 `anim_track.hpp`）下按声明顺序覆写/混合于 `spans[].color` 之上。
  - **`tracking_offset` 行轴累积公式**：沿行步进轴累积施加（**非**绕单元 `pivot`），且不含行尾字距：`cum[i] = sum_{k=0}^{i-1} trk[k]`，`ΔL = cum[M-1]`；按对齐方式平移：`left` → `cum[i]`，`center` → `cum[i] - 0.5 * ΔL`，`right` → `cum[i] - ΔL`（RTL 基础方向下镜像）。
- **双层逐行视觉段 `karaoke_sweep`**：
  - 取代离散 `span` 模型，采用**双层遮罩合成**：将当前活跃词拆分为**逐行连续视觉段（per-line contiguous visual runs）**，以累计步进宽 `W_total = sum(run.advance_w)` 参数化词内进度 `p = clamp((local_ts - w.start_ms) / (w.end_ms - w.start_ms), 0, 1)`。
  - 每段填充比例 `f = clamp((p * W_total - W_start) / run.advance_w, 0, 1)`：LTR 段从左向右扫 `[x0, x0 + f * adv]`，RTL 段从右向左扫 `[x1 - f * adv, x1]`，垂直裁剪覆盖整行墨迹高度（兼容斜体出界）。
- **内置高频预设语法糖**：`typewriter` / `fade_up` / `pop_in` / `wave_loop` / `karaoke_sweep`（展开为原生 C++ 快路径）。

### 9.3 高性能渲染、两级字节加权缓存与 `CachedRenderPlanBuilder`

1. **排版与动画解耦**：文案/样式不变时 `SheenBidi` + `libunibreak` + `HarfBuzz` 仅运行 1 次，产出 `CachedTextLayout`（各字素基准坐标、`pivot`、Glyph ID）。
2. **两级字节加权 LRU 缓存**（严格按 `w * h * bpp + overhead` 计量字节，绝不按条目数粗略计数）：
   - **预算上限**：桌面端 `TextRasterCache` **64–128 MiB**（默认 96 MiB）、`GlyphBitmapCache` **32–64 MiB**（默认 48 MiB）；移动端 `TextRasterCache` **16–32 MiB**（默认 24 MiB）、`GlyphBitmapCache` **8–16 MiB**（默认 12 MiB）。
   - **字形缓存键**：`(face_id, var_axes_hash, glyph_id, quantized_px, quantized_stroke_px, subpixel_bin_x, is_color)`（`var_axes_hash` 编码可变字体轴坐标与合成粗体/斜体标志）。
   - **动态 `font_size` √2 Mip 分桶**：当 `!font_size.is_constant()` 时，将光栅化字号按 √2 幂次分桶 `mip_px = pow(sqrt(2), ceil(log(req_px) / log(sqrt(2))))`（钳位至 `[8, kMaxGlyphMipPx]`），再以 `req_px / mip_px ∈ (0.707, 1.0]` 预乘双线性下采样（纯缩放类动效优先引导走 `LayerTransform::scale_x/y`）。
   - **子像素分桶与旋转/缩放重采样**：仅平移且 `px <= 48` 时采用 **1/4 像素水平子像素分桶**（`bin_x = floor(frac(x) * 4) ∈ {0..3}`，经 `FT_Outline_Translate(bin_x * 16, 0)`）；含旋转/缩放或 `px > 48` 动画时置 `subpixel_bin_x = 0`，字形在预乘 Alpha 下附带 **1px 透明边缘**，使用预乘双线性（或 Catmull-Rom）重采样消除裁边与暗边。
   - **Pass 2 脏包围盒阴影模糊**：仅对活跃可见单元的紧凑脏包围盒 `union(visible_unit_bboxes) + ceil(3 * shadow_blur_px)` 执行可分离高斯模糊；当 `shadow_blur_px >= 8.0` 时先 `0.5×` 下采样模糊再上采样。
   - 无逐字动画直接命中整句 `TextRasterCache`；有逐字动画时每帧纯数学求值各单元仿射变换（`< 5μs`）并从 `GlyphBitmapCache` 合成（Phase 1B）；Phase 2 平滑升级至 **GPU Glyph Atlas + Instanced Quads**。
3. **静态 `anim_padding` 与 `CachedRenderPlanBuilder` 接入**：
   - **静态最坏 `anim_padding`（C++ 预设）**：由最大 `offset_x/y`、最大 `scale_x/y`、三次贝塞尔 `Y(s)` 在 `s ∈ [0,1]` 上的解析超调极值及旋转后单元对角半长 `0.5 * hypot(w, h)` 静态求得，并同步补偿锚点。
   - **`CachedRenderPlanBuilder` 管线改造**：新增 `text_bindings_` 与 `subtitle_bindings_`，区间复用时原地刷新 `TextRenderOp::local_ts` 与 L1 `EffectParams`（`TextStyleParams`）；更新 `find_effect_owner_clip()` 识别 `TextRenderOp`；移除 `!spec->compound_clips.empty()` 缓存绕过，新增按 `(compound_id, version, active_interval)` 索引的**复合片段子树缓存**。

---

## 十、花字预设、文字模板与现有 Lua 5.4 沙箱复用

### 10.1 花字预设、文字模板、9-Slice（`ThorVG`）与安全守卫

- **花字预设（Text Style Preset）**：`TextStyleParams` + `spans[]` + `effects[]`（`.yafx`）+ `animators[]` 的单片段配方。
- **文字模板（Text Template，如综艺气泡、Lower Third 信息条、片头标题卡）**：多图层参数化小合成，组合 4 类元素：
  1. **底图/动效背景层**（文字下方 `layer`）：Lottie 矢量动效与 SVG/9-Slice 九宫格底板（统一复用仓库内置 **`ThorVG`**）、透明视频/动图、或程序化 `.yafx` 底板（毛玻璃/扫描框/动态下划线）；
  2. **文字槽位层（1~N 个 `ClipKind::text`）**：如 `title` + `subtitle`；
  3. **前景装饰层**（文字上方 `layer`）：高光扫过、粒子 Lottie、Track Matte 遮罩；
  4. **包围盒联动（Layout-Driven Binding）**：由排版引擎 `measure_text_bounds()` 产出真实 `(text_w, text_h, line_count)` 驱动底板拉伸、9-Slice 尺寸、`.yafx` `u_content_size` 或贴纸相对锚点（如闪星永远贴在文字右上角）。
- **9-Slice（`ThorVG`）规范**：
  - 参数：`slice_insets: {top, right, bottom, left}`（源逻辑像素）、可选 `content_insets: {top, right, bottom, left}`（气泡文字安全区）、`edge_mode: stretch | tile`（默认 `stretch`）、`center_mode: stretch | tile`（默认 `stretch`）。
  - 退化目标保护：当 `target_w < left + right` 时，按 `target_w / (left + right)` 等比收缩左右角块（高度同理）。
  - 矢量预光栅化：先按 `source_logical_size * raster_scale` 经 `ThorVG` 预光栅化 SVG 源图，再将 `slice_insets` 乘以 `raster_scale` 执行 9-Slice 拼装。
- **`compound_clips` 递归安全与画布继承**：
  - `draft_validator` 与 `PlanCompiler::compile_sequence()` 共同维护 `visited` `const SequenceSpec*` 栈与 **`kMaxCompoundDepth = 8`**，检测到循环引用或深度 `> 8` 返回 `ErrorCode::invalid_argument`。
  - 复合片段的 `logical_canvas_width/height` 默认 `0` 表示继承父序列（避免在 1080p/4K 下退回 `1280×720` 默认值），配合 `LayerSizingMode::native_size` 支撑包围盒联动模板。
- **模板包安全守卫**：
  - 所有模板资产、脚本、SVG、Lottie 路径强制通过 `is_safe_relative_package_path()` 校验；
  - 在 `ThorVG` SVG/Lottie 加载器中彻底禁用外部 URI 加载（`file://`、`http://`、`https://`）；
  - 强制资源上限：解压后总大小 `<= 32 MiB`、文件数 `<= 256`、SVG/Lottie 节点/图层数 `<= 4096`、DOM 嵌套深度 `<= 64`。
- **分期落地**：
  - **Phase 1（草稿展开）**：模板包按参数展开为标准多 `layer` 片段组（零新算子，展开后仍可微调每层）；
  - **Phase 2（参数化复合片段）**：接入 `SequenceSpec::compound_clips`，L1 热更文案槽位实时联动重算底图布局。

### 10.2 复用现有 `.yafx` Lua 5.4 沙箱引擎（[`lua_effect_evaluator.hpp`](../src/yacut/effect/lua_effect_evaluator.hpp)）

从 `lua_effect_evaluator.{hpp,cpp}` 下沉抽离通用 **`LuaSandboxVm`**，保持 2 MiB 堆内存上限、冻结白名单 `math`/`string`/`table`、独立 `_ENV` 及**跨 `longjmp` 无非平凡 C++ 局部变量**不变量，并补齐以下跨场景安全与确定性契约：

- **Chunk 缓存键与确定性辅助库**：`run_protected(sha256_source_key, ...)` 按**脚本源码 SHA-256**（而非 `package.sha256`，避免多脚本模板碰撞）索引；向沙箱暴露冻结的纯函数辅助库 `yacut.hash01(seed, idx)`（SplitMix64 → `[0, 1)`）与 `yacut.bezier(x1, y1, x2, y2, u)`（`eval_cubic_bezier_1d`）。内置预设保持纯 C++，不懒创建 `lua_State`。
- **分域指令预算、单元上限与 SoA 输出**：
  - 指令数熔断预算（2 MiB 堆上限不变）：`effect` = **`10,000`**、`template_expr` = **`20,000`**、`text_animator` = **`min(200,000, 10,000 + 500 * unit_count)`**。
  - 动画单元数硬上限 **`kMaxAnimatedUnits = 512`**（超出时自动降级 `grapheme → word → line` 或截断并输出诊断告警）。
  - Lua 逐字动画脚本返回扁平 **SoA 数组**（`dx/dy/sx/sy/rot/opacity`，省略字段视作恒等变换）以降低 GC 压力；超时或 OOM 时确定性回退至恒等变换并记录告警。
- **强制 Lua `bounds_padding` 与硬安全钳位**：
  - Lua 动画包 `manifest.json` **必须**声明 `bounds_padding: {top, right, bottom, left}`（或 `max_offset_px` + `max_scale`），校验 `>= 0`。
  - 硬安全钳位：单边外扩 `<= min(2048, max(logical_canvas_w, logical_canvas_h))` 逻辑像素；物理纹理尺寸 `<= min(gpu_max_tex_dim, 8192 desktop / 4096 mobile)`；运行时将 Lua 输出的各单元位移/缩放钳位在声明的 `bounds_padding` 内，且 `LayerTransform` 锚点始终对齐未外扩的紧凑逻辑文字包围盒。

| 场景 | 是否复用 Lua 5.4 沙箱 | 说明 |
| --- | --- | --- |
| **花字 `.yafx` 特效参数动画**（火焰/霓虹/故障等） | ✅ **已原生支持（零改动）** | 挂在 L2 `clip.effects[]`（整段或局部 `[start, end)`）上直接复用现有 `LuaEffectParamEvaluator`（预算 `10,000`） |
| **自定义逐字/逐词动画脚本**（非标物理弹簧、定制节奏、AI 生成逐字动效） | ✅ **非常适合复用** | 每帧单次纯函数调用返回 SoA 数组（预算 `min(200,000, 10,000 + 500 * unit_count)`，上限 512 单元）；天然保证 Seek/倒放确定性一致 |
| **文字模板包围盒联动表达式**（类似 AE Expressions） | ✅ **非常适合复用** | 根据 `title_bounds` / `subtitle_bounds` / `canvas` 动态计算底板尺寸、9-Slice 与贴纸锚点坐标（预算 `20,000`） |
| **高频内置逐字预设**（`typewriter` / `fade_up` / `pop_in` / `wave_loop`） | ❌ **原生 C++ 快路径** | 参照 `DirectUniformEvaluator` 原则：无脚本时不懒创建 `lua_State`，零 VM 开销 |
| **底层排版、塑形与像素光栅化** | ❌ **纯 C++20** | FreeType / HarfBuzz / SheenBidi / libunibreak 绝不进脚本层 |

---

## 十一、线程模型、执行器亲和性与零 UI 阻塞 IO 契约

严格复用现有 [`EditorRuntime`](../src/yacut/editor/editor_runtime.hpp) 分层执行器与 [`.agents/rules/concurrency-sync.md`](../.agents/rules/concurrency-sync.md) 同步规范，**不新增任何常驻线程池**，并守住 **控制面（UI 线程）零磁盘 IO** 红线：

### 11.1 执行器与线程分配

| 阶段 / 操作 | 归属执行器 / 线程 | 核心约束与理由 |
| --- | --- | --- |
| **字体路径登记** (`load_draft` / `register_font`) | **控制面 (`control` / UI 驱动线程)** | `control` 为 `InlineExecutor` 直接跑在 UI 线程，**严禁做磁盘 IO**；仅记录轻量路径元信息 `{font_id, path, face_index}`（微秒级）。 |
| **字体文件后台预加载** | **`EditorRuntime::prewarm` strand (`prewarm_pool`)** | 草稿加载后随视频首拍预热在后台异步读盘，构建不可变堆缓冲 `FontBuffer` 与不可变 `hb_face_t`（受 `CancelView` 取消治理），首帧播放零冷启掉帧。 |
| **渲染期按需兜底加载** | **`EditorRuntime::pool`（`clip_io_exec` / 字幕工作线程）** | 若首帧先于预热到达，在 `pool` 工作线程按需读盘；通过 `std::mutex + std::condition_variable` 做 **Single-Flight 去重**（同 `ClipSessionManager::opening_clips` 模式），避免同帧多片段重复读取同一大字体文件。 |
| **阶段 1 轨道文字** (`TextRenderOp`) | **`OpContext::clip_io_exec(clip_id)`**（`pool` 上每片段 `SerialExecutor`） | 与 `ImageLoadOp` 一致：同帧多片段并发排版光栅化、绝不阻塞 GPU strand；同 `clip_id` 串行化避免连续帧重复算布局。 |
| **阶段 2 顶层字幕** (`SubtitleRenderOp`) | **CPU 光栅化跑在 `pool`**（与主场景 DAG 经 `when_all` 并行）→ **叠加跑在末端 Sink (`IGpuContext::executor()` / `render` strand)** | 主视频解码合成与字幕 CPU 光栅化并行执行，静态字幕 99% 直接命中缓存；`CompositorOp` 出帧后零等待带 `SubtitleOverlayDesc` 进 GPU ODT Pass。 |
| **GPU 上传 / 色彩 / `.yafx` / 合成 / Post-ODT** | **`IGpuContext::executor()`**（纯 CPU 回落 `EditorRuntime::render` strand） | `pool` 工作线程只产出 CPU 像素，绝不触碰 Vulkan/Metal 上下文。 |
| **UI 拾取查询** (`query_clip_bounds` / `hit_test`) | **UI 调用线程（纯只读，零 IO）** | 字体已就绪时查 `CachedTextLayout` / 无锁 HarfBuzz 度量；若字体仍在后台加载中，返回 `not_ready` 或上一帧缓存，**绝不在 UI 线程同步读盘**。 |
| **音频线程池** (`audio_pool`) | **完全隔离** | 文字/字幕任务绝不进入 `audio_pool`，守住音频零欠载红线。 |

### 11.2 第三方库并发安全、缓存隔离与取消治理

1. **FreeType 线程局部 RAII（`ThreadLocalFreeTypeContext`）**：
   - 每条 `pool` 工作线程独享 1 个 `FT_Library` + 线程局部 LRU `FT_Face` 缓存（键 `(font_id, face_index)`）。
   - 每个 `FT_Face` 条目必须持有 `std::shared_ptr<const FontBuffer>` 保活底层堆内存，防止草稿卸载后悬空；线程退出析构时严格先 `FT_Done_Face` 清空本地缓存，再 `FT_Done_FreeType`。
2. **HarfBuzz 跨线程无锁共享**：
   - `hb_face_t` / `hb_font_t` 经 `hb_blob_create(..., HB_MEMORY_MODE_READONLY)` + `hb_ot_font_set_funcs()` 构建并调用 `hb_*_make_immutable()` 后跨任意线程并发只读 `hb_shape()` 安全；每帧仅使用栈/线程局部 `hb_buffer_t`。
3. **缓存同步与实例隔离（遵循 `concurrency-sync.md`）**：
   - `TextRasterCache`、`CachedTextLayout`、`GlyphBitmapCache` 按 **`OpContext`** 隔离（`Player` / `Exporter` / `Grabber` / `clone()` 各自独立，并发导出与实时预览零锁竞争、零缓存污染）。
   - 单个 `OpContext` 内每张缓存表使用一把简单 `std::mutex`，严格遵循 **“持短锁查表 → 释放锁在锁外执行排版/光栅化 → 持短锁写回”**，绝不持锁跑 FreeType/HarfBuzz/ThorVG；三张缓存表互不嵌套加锁，零 ABBA 死锁。
4. **代次取消治理**：
   - `TextRenderOp` 与 `SubtitleRenderOp` 统一通过 `core::run_on<NodeOutputs>()` 执行，享有入队前、切线程后、出站前 3 道 `EpochSource` / `CancelView` 硬取消门，快速 Scrub 拖拽时过期任务立即短路放弃。

### 11.3 缓存生命周期与性能 / 资源基线预估（排查对照表）

#### 6 阶段产物资源占用与单次/命中代价

| 阶段 | 产物与缓存归属 | 缓存策略 | 内存 / 显存占用预估 | CPU 代价（`pool` / `prewarm`） | GPU 代价 |
| --- | --- | --- | --- | --- | --- |
| **0. 字体加载** | `FontBuffer` + 不可变 `hb_face_t`（`FontRegistry` 快照） | 工程级全局只读共享 | 英文 `0.3–1 MB`；中文单字重 `8–18 MB`；COLRv1 Emoji `~2.5 MB`；`.ttc` `30–80 MB`（上限 `64–128 MiB`） | 首次 `2–15 ms`（`prewarm_pool` 异步，UI 0 阻塞） | `0` |
| **1. 线程雕刻台** | `FT_Library` + `FT_Face`（`ThreadLocalFreeTypeContext`） | 每工作线程 `thread_local` LRU | 单 `FT_Face` `10–50 KB`（共享堆字节零拷贝） | 首次 `0.1–0.5 ms`；命中 `< 0.1 μs` | `0` |
| **2. 排版蓝图** | `CachedTextLayout`（`OpContext`） | 按句 LRU | 30 字约 `2–4 KB`（100 句 `< 0.5 MB`） | 首次 30 字 `0.05–0.2 ms`；命中 `< 1 μs` | `0` |
| **3. 单字印章** | `GlyphBitmapCache`（`OpContext`） | 字节加权 LRU（桌面 `32–64 MiB` / 移动 `8–16 MiB`；字号动画走 $\sqrt{2}$ Mip 分桶） | 1080p 48px 汉字（含描边）`~6 KB`（32 MiB 存 5,000+ 字）；4K 96px `~22 KB`（存 1,400+ 字） | 首次单字 `30–120 μs`（COLRv1 Emoji `150–400 μs`）；命中 `< 0.5 μs` | `0` |
| **4. 整句成品贴纸** | `TextRasterCache`（`OpContext`，`native_size` 紧凑包围盒） | 字节加权 LRU（桌面 `64–128 MiB` / 移动 `16–32 MiB`） | 1080p 单句（`~800×80`）`~250 KB`；4K（`~1600×160`）`~1 MB`（较全屏 4K 省 ~30×） | 静态命中 `~0 μs`；首帧/逐字动画 30 字 4-Pass `0.1–0.4 ms`（带脏框阴影模糊 `0.3–0.8 ms`） | `0` |
| **5. GPU 上传与合成** | 小纹理复用 + 场景合成 / Post-ODT Pass | 静态字幕按版本号复用显存纹理（仅换句传 1 次） | 活跃 1–3 条：1080p `0.5–1.5 MB`，4K `2–6 MB`；局部 `.yafx` 火焰单张 `1–3 MB` | `~0 ms` | 上传 `0.02–0.08 ms`；叠 1 矩形 `0.02–0.05 ms`；`.yafx` 火焰 `0.2–0.6 ms` |

#### 典型场景单帧稳态基线（1080p @ 60fps，单帧预算 `16.6 ms`）

| 场景 | 命中缓存层 | 每帧 CPU 耗时（后台） | 每帧 GPU 耗时 | 活跃 VRAM | 异常排查警戒线 |
| --- | --- | --- | --- | --- | --- |
| **静态字幕 / 静态标题** | 全命中（0→5） | `≈ 0 ms` | `~0.03 ms` | `~0.3 MB` | CPU `> 0.1 ms` 说明 `TextRasterCache` 键漂移/未命中 |
| **逐字弹跳 / 卡拉 OK** | 命中 0–3（重跑阶段 4 + 上传） | `0.2–0.6 ms` | `~0.06 ms` | `~0.5 MB` | CPU `> 2 ms` 排查是否误触发整句重排版或全画布模糊 |
| **轨道花字 + 局部 `.yafx` 火焰** | 命中 0–4（仅跑 `.yafx` GPU Shader） | `≈ 0 ms` | `0.3–0.7 ms` | `2–4 MB` | VRAM 暴涨排查 `bounds_padding` 或 `zoom_bucket` 上限 |

#### 实测 Profile 对照与待演进优化项（2026-12-22，720p 3.0s，GOP=60）

- **已验证优化收益**：
  - `Host-Debug --cpu` 导出 `25-sub-burn`（90 帧）：`6647 ms → 2130 ms`（**3.12×**，字幕额外开销由 `+5050 ms` 降至 `+532 ms`）；
  - `Host-Debug` `YACutGrabber` 30 帧抽帧 `25-sub-burn`：`3443 ms → 1772 ms`（**1.94×**）；
  - `MSVC RelWithDebInfo` 导出 `23-text-anim`（逐字动画 + 阴影描边）：`4625 ms → 3865 ms`（`-760 ms`）。
- **后续演进待办**：
  1. `TextRenderOp` 补齐阶段 5 GPU `TextureRef` 缓存（按 `rkey` 复用显存纹理，消除静态轨道文字每帧 `cpu_buffer` 上传）；
  2. 硬件编码器探测结果按进程缓存，降低短导出冷启动探测开销；
  3. **外挂 `subtitle` 轨局部样式与特效覆盖（Phase 2 需求记录）**：当前外挂字幕轨（`.srt` / `.vtt` / `.asr.json`）支持 `params.tracks.<sub_id>.text_style` 全局样式与逐字动效；后续支持在外挂字幕轨上按 Cue ID、时间窗或关键词规则声明局部 `spans[]` 样式与局部 `[start, end)` `.yafx` GPU 特效，免去为局部花字把整片外挂字幕拆分为视频轨独立 `ClipKind::text` 片段。
