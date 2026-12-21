# YACut.CLI (WIP)

**YACut.CLI** 目标是面向 AI Agent 的音视频剪辑引擎与 CLI 工具链：提供无 GUI 依赖的命令行接口，让 AI Agent 通过读写 JSON 草稿与调用命令完成素材探测、剪辑编排、基础转场、校验与导出。（完善中）

> **当前状态**：仓库已提供平台无关的引擎核心、Windows / macOS / Linux 后端、桌面预览程序，以及**独立无头命令行工具 `yacut`（`apps/yacut_cli`，Milestone 2 已收口）**——支持结构化 `--json` / JSONL 协议、Draft v1 JSON Schema 与字段级校验器、Workflow/Export Preset 与单遍音频感知，可供 AI Agent 直接编排与交付。
>
> **状态速览**：
>
> | 能力 | 状态 |
> | --- | --- |
> | `yacut` 无头 CLI（`presets` / `doctor` / `--version` / `probe` / `validate` / `inspect-video` / `extract-audio` / `audio analyze` / `export`） | ✅ 可用 |
> | Draft v1 JSON Schema、字段级校验器与 Preflight | ✅ 可用 |
> | Windows / macOS / Linux 桌面与嵌入式后端 | ✅ 已落地（Ubuntu 24.04 无头构建/单测/压测/Sanitizers/Fuzz/`clang-tidy-diff` 已通过，仅余物理 Linux GPU/VA-API/NVDEC/V4L2/ALSA 硬件回归） |
> | iOS / Android / HarmonyOS 后端 | 🟡 仅目录占位 |
> | 遮罩 / 调节层 / 复合片段 / 字幕轨 / 运动跟踪 | 🟡 未完成，详见 [known_issues](docs/known_issues_2026-12-17.md) |
>
> **近期重点**：音视频、图形与**严格专业级色彩管理**底座已全面夯实——跨 Metal / Vulkan / CPU 共享色彩数学单一事实源（SSOT），采用 **`RGBA16F` 线性预乘 Alpha 工作空间**、精确区分 sRGB / BT.709 / PQ / HLG / ACEScct 传递函数与 Bradford CAT 色域矩阵，内置 **ACES 2.0 (`WorkingColorSpace::aces_cg`) + 桌面端 OpenColorIO v2（内置 ACES 2.0 / 外部 `.ocio` / `.cube` 3D LUT + ACEScct Log Shaper 65³ 3D LUT）**、无头图片 ICC v2/v4 解析与 10-bit HDR 监视器直通预览（`Metal EDR` / `Vulkan HDR10·scRGB`）及 `mdcv`/`clli` 导出闭环；同时已完成**统一三段式草稿模型（`DraftDocument` L3/L2/L1 自动降级 + `update_params` JSON Merge Patch 热更）、泛型关键帧动画系统（`core::AnimTrack<T>` + `ValueInterpolator<T>`，含比例缓动 / Value Graph 相对手柄 / `Vec2·3` 弧长空间路径）、动态 `.yafx` 转场资源包 Phase 1–5 全链路（离线 `pack_yafx.py` 跨平台 SPIR-V/MSL 多着色器打包与加载期 SPIR-V 门禁校验 + 内置 Lua 5.4.7 纯函数脚本沙箱 `LuaEffectParamEvaluator` + Phase 5 Multi-Pass 声明式 GPU 编排 `shaders{}` / `"rt_*"` 临时 RT 乒乓与早释放 / `builtin:*` 条件短路 + `burn_wipe.yafx` / `burn_wipe_lua.yafx` / `glow_burn_wipe.yafx` 样板包 + Metal/Vulkan `ICustomShaderRenderer` + `EffectGpuCache` + 声明式 `track.transitions[]` `handle`/`ripple`/`overflow` 展开 + `params.effects[id]` L1 关键帧热更与 `bypass` + `YACutEditor::register_effect_package`）、全端合成器旋转/锚点/透明度/四边 UV 裁剪（CPU / Metal / Vulkan）、音频 L1 `EffectParamsVersion` 64-sample Sub-block 音量关键帧与 ~5ms Gain Ramping、以及线程安全的图层包围盒与点击拾取 API（`query_clip_bounds` / `hit_test` / `query_layer_bounds`）**；并覆盖全平台硬件编解码与许可分流软编、**带 Alpha 透明视频导出**（`ProRes 4444/XQ · WebM VP9 Alpha · macOS HEVC Alpha`）、Apple/Win/Linux 外部显存零拷贝直通与 D3D11VA 共享纹理池化、WebP 图片编码、跨平台 **SVG 与 Lottie（均由内置 MIT ThorVG v1.0.0 解码）**矢量动效解码、APNG/Animated WebP 多帧播放、Linux ALSA/PipeWire 音频输出与静音自动降级，以及体系化的 **端到端性能基准与内存水位回归套件（[benchmarks/](benchmarks/README.md)）**。完整现状盘点、特效资源包设计、草稿实现计划、全平台能力矩阵、色彩管理设计、合规方案与性能演进基线详见 [docs/effect_package_design.md](docs/effect_package_design.md)、[docs/draft_implementation_plan.md](docs/draft_implementation_plan.md)、[docs/media_support_audit.md](docs/media_support_audit.md)、[docs/media_format_support_matrix.md](docs/media_format_support_matrix.md)、[docs/color_management.md](docs/color_management.md)、[docs/video_encoding_plan.md](docs/video_encoding_plan.md) 与 [benchmarks/reports/INDEX.md](benchmarks/reports/INDEX.md)。

---

## 已完成能力

> 当前引擎核心与桌面端基础链路已打通并通过全量单元测试与对抗压测（详见 [docs/engine_smoke_stress_report.md](docs/engine_smoke_stress_report.md)）。

### 1. 引擎架构与运行时
- **C++20 协程与分层执行器**：以无栈协程（`Task` / `when_all`）串联解封装、解码、色转、合成、混音与编码阶段；配合线程池、轨道独立 Strand、专属单线程 GPU 执行器、独立音频线程池与预热/定时执行器，统一经 `run_on` 调度。
- **拉模式背压与全链路可取消**：采用空槽事件驱动拉模式 + `TokenAdmission` 背压限制在途帧数；通过 `EpochSource` 代次与 `CancelView` 在停播、Seek、草稿重建时毫秒级打断在途 IO 与解码（极端超时交由后台安全回收，杜绝强拆 UAF）。
- **统一编辑器与三门面热复用**：`YACutEditor` 持有终身稳定的 `player()` / `exporter()` / `grabber()` 门面，支持 `retarget` 原位热复用已打开的解码会话与离屏 GPU 渲染器，以及 `clone()` 轻量克隆并发（边播边后台导出）。
- **帧率参数化与按形态切换**：帧率通过 `EditorConfig::fps` 注入编辑器（默认 `30/1` 有理数帧率），切换 `Player` / `Exporter` 时可按目标配置独立覆写（如 30fps 预览、60fps 导出），`Grabber` 不受帧率影响。
- **跨平台解耦与后端注册**：核心层零平台 SDK 依赖，经 `BackendRegistry` 按平台动态发现硬解/GPU 渲染/图像解码等后端，不支持时自动平滑回落 FFmpeg 软解与 CPU 渲染。

### 2. 解封装与编解码正确性
- **统一时间轴与 DTS/PTS 同原点**：容器读取器按流级 `time_base` 精确计算非负呈现起点 `origin_`（消除微秒量化偏差，并防止音频负 priming 拉偏视频零点），统一将 `packet.dts` 与 `packet.pts` 锚定到同一原点，消除人为 `dts > pts` 与先 Seek 后首读错位；自动过滤音频内嵌封面图（`AV_DISPOSITION_ATTACHED_PIC`）。
- **Edit List 与编码延迟透传**：全链路透传 `AV_PKT_FLAG_DISCARD`（负 PTS Edit List 预滚关键帧照常送入解码器维持 DPB/MDCT 状态，输出帧丢弃）、音频 `AV_PKT_DATA_SKIP_SAMPLES` 及流级 `initial_padding` / `trailing_padding` / `seek_preroll`，准确裁剪 AAC priming 样本；兼容首包非关键帧脏 MP4 与非零起点 MPEG-TS 无索引流自动回退寻址前序 IDR。
- **全格式视频解码与复杂码流治理**：支持 H.264 / HEVC（8/10-bit Main10，支持 1~4 字节 AVCC/HVCC NAL 长度前缀与 H.264/HEVC 非参考帧追帧跳过）/ AV1（8/10-bit）/ VP9（8/10-bit 含 WebM Alpha）/ VP8 / Apple ProRes（422/HQ/LT/Proxy/4444 Alpha）/ MJPEG / MPEG-4 / MPEG-2 / WMV / VC-1 / H.263 / 动图（GIF / APNG / Animated WebP）与观察性 H.266/VVC；基于 `KeyframeIndex` 实现同 GOP 正向免 Seek/Flush 续解；倒放支持有界帧/字节滑窗并在超长 GOP 下自动分段子窗口回退（防 OOM），兼容分层 B 帧、Open-GOP、Dolby Vision 8.x 基底层（Profile 5 显式拦截）与片尾 EOF 排空。
- **全格式音频编解码、声道布局与容错**：优先 Windows Media Foundation / Apple AudioToolbox 原生编解码，自动回落通用 FFmpeg 软解/软编（AAC / MP3 / PCM·WAV / FLAC / Opus / ALAC / Vorbis / AC-3 / E-AC-3 / DTS / WMA / AMR）；支持平台音频解码器运行期自动回落 FFmpeg 软解，坏/不可解音频片段在预览与导出中统一平滑降级静音，不中断其它音轨、视频播放或整体导出；全链路保留 `core::ChannelLayout` 并按 ITU-R BS.775 下混，`AudioMixer` 内置 C1 软限幅防爆音（Soft Limiter）。
- **展示方向自动纠偏**：全链路解析容器 Display Matrix（90°/180°/270°、镜像翻转、非均匀矩阵缩放行范数并入有效 SAR 与 `rotate` 标签）及 SAR，确保手机竖拍与变形像素素材在预览、抽帧与导出中方向与比例一致。

### 3. 多轨编排、播控与音画同步
- **声明式三段式草稿、泛型关键帧与多轨时间线**：采用统一三段式 JSON（Draft v1：L3 `canvas` 支持精确宽高或语义化 `preset`/`aspect` 快捷写法 + `assets{}` + L2 `tracks[]` + L1 顶层 `params{}`）与不可变内存模型 `DraftDocument`，支持 `load()` L3/L2/L1 自动降级、防假 Diff 规范化及 `update_params(json)` RFC 7396 播放态热更（暂停态自动刷静帧，`Exporter` 非运行态自动 `detach→attach`）；内置泛型关键帧系统 `core::AnimTrack<T>`（支持 `double`/`int64`/`BigNumber`/`bool`/`Vec2·3·4`/`ColorRGBA`/`string`、比例缓动 / Value Graph 相对手柄 / `Vec2·3` 弧长空间路径）；覆盖多视频轨（默认轨道下标继承 `layer`、`has_audio` 音画分离）、多音频轨、静态图片轨（WIC / ImageIO / FFmpeg + 内置 MIT **ThorVG v1.0.0** SVG 矢量图解码，含 10-bit HEIC/AVIF 主图挑选与无头 ICC v2/v4 色彩管理）、动图与矢量动效多帧时间轴（GIF / APNG / Animated WebP + 内置 MIT **ThorVG v1.0.0** Lottie 解码；SVG 与 Lottie 均由内置 ThorVG 解码）、片段变速/倒放（内置零依赖纯 C++20 WSOLA **变速不变调 `preserve_pitch`**，默认开启，正放/倒放与预览/导出同源确定性）、画中画（位移/缩放/旋转/锚点/透明度/水平垂直镜像 `flip_x`/`flip_y`/四边 UV 裁剪，以及 Clip 级 L1 扩展混合模式 `source_over`/`add`/`multiply`/`screen`/`overlay`/`soft_light`，全端 CPU·Metal·Vulkan 与关键帧全通）、**声明式 `track.transitions[]` 与动态 `.yafx` GPU 转场资源包（Phase 1–5 全通）**（支持 `handle`/`ripple` 展开、`alignment` 对齐、`overflow` 定格/循环/透明、伴随音频交叉淡化、内置 Lua 5.4.7 纯函数参数脚本沙箱、Phase 5 Multi-Pass 声明式 GPU 编排 `shaders{}` / `"rt_*"` 临时 RT 乒乓 / `builtin:*` 条件短路与 `glow_burn_wipe.yafx`、Metal/Vulkan `ICustomShaderRenderer`、`params.effects[id]` L1 关键帧热更与 `bypass` 硬切、`YACutEditor::register_effect_package` 逻辑 ID 注册，兼容隐式 `cross_dissolve` 叠化）、音频 L1 热更（`volume` 64-sample Sub-block 关键帧与 ~5ms Gain Ramping 防爆音 + `mute` / `fade_in` / `fade_out`）、离线占位片段，以及线程安全的纯 CPU 包围盒与画布点击拾取 API（`query_clip_bounds` / `hit_test` / `query_layer_bounds`）。
- **播控与连续 Scrub**：支持播放/暂停/停止/Seek/循环、异步预热（`prepare`）、`core::TransportSnapshot`（含 `duration` / `progress`）进度推送以及连续拖动优化（Scrub 期间保留双向解码窗口，来回微调零 Flush/零 Seek 命中缓存）。
- **硬件主时钟 AV Sync 与无声卡降级**：`PlaybackClock` 在实时播放期由音频硬件回调接管主时钟（自动扣除声卡/蓝牙延迟、静音期保持晶振锁定、断流平滑回落墙钟、片尾排空硬件缓冲），无声卡环境下自动静音播放降级；音频解码窗对 ±2ms 外的正向空洞自动补静音、负向重叠自动截断，防止静默漂移。

### 4. 严格专业色彩管理与 GPU 渲染管线
- **跨后端色彩数学单一事实源（SSOT，零端间色差）**：Metal / Vulkan / CPU 共享同一套严格色彩数学实现（编译期 `constexpr` 查表），涵盖标准 YUV↔RGB 矩阵（BT.601 / BT.709 / BT.2020 NCL × Limited / Full Range）、含 **Bradford CAT（D65↔D60 色适应）** 的 CIE xy 线性色域转换 3×3 矩阵（BT.601 / BT.709 / Display P3 / BT.2020 / ACES AP0·AP1 / 相机广色域）、精确区分 **sRGB vs BT.709** / **PQ (ST 2084)** / **HLG (ARIB STD-B67 + BT.2100 OOTF)** / **ACEScct** 传递函数，以及 ITU-R BT.2390 EETF HDR→SDR 软滚降色调映射。
- **线性预乘工作空间、显式色彩契约、素材级 IDT `.cube` 与 ACES 2.0 / OCIO v2**：全管线统一为**预乘 Alpha（Premultiplied Alpha）**并默认在桌面端采用 **`RGBA16F` 线性光工作空间**（彻底消除非线性混合变暗、8-bit 量化色带与透明缩放/旋转黑边；移动端默认 8-bit，可按需通过 `WorkingPrecision` 显式开启 `RGBA16F`）。支持工程级 `EditorConfig::WorkingColorSpace`（`bt709_sdr` 默认 / `display_p3` / `bt2020_hdr` 线性 HDR 直通保留 `>1.0` 高光 / **`aces_cg` 强制 `RGBA16F` 线性 AP1 管线**）、草稿素材级 IDT `.cube` 3D LUT（`assets[id].idt` 声明 `lut` / `output_transfer` / `output_primaries`，加载期自动融合 EOTF + Bradford 色域矩阵烘焙为线性工作空间，支持混剪不同相机 Log 素材）与显式输入/输出色彩管理契约（`ColorManagementConfig`）：桌面端可选接入 **OpenColorIO v2（BSD-3）**，支持内置 **ACES 2.0 Studio/CG 配置**、外部 `.ocio` 配置、Look 与 `.cube` 3D LUT，经 **ACEScct Log Shaper + 65³ float 3D LUT** 直通 Vulkan / Metal / CPU 管线（移动端自动跳过 OCIO 保持零重依赖，走轻量内置 Bradford CAT + `.cube` 后端）；静态图片解码内置纯 C++ 无头 **ICC v2/v4** 色彩配置解析，视频支持 16 种 8/10-bit 核心像素格式与 12/16-bit 零 `libswscale` 归一化。
- **多后端 GPU 渲染与外部显存零拷贝**：
  - **macOS（Metal）**：VideoToolbox 8/10-bit 硬解 `CVPixelBuffer → CVMetalTextureCache` 零拷贝导入、GPU 色转与多轨合成、`CAMetalLayer` 零回读上屏（支持 **Metal EDR `RGBA16Float + ExtendedLinear*` HDR 直通预览**，SDR 屏自动 BT.2390 软滚降），以及 **`Metal → IOSurface CVPixelBuffer → VideoToolbox` 导出零回读直通**（NV12 / P010 / P210）。
  - **Windows（Vulkan）**：D3D11VA 8/10-bit 硬解（含 `VK_KHR_external_memory_win32` 外部显存零拷贝导入与 `SharedD3D11TexturePool` 共享纹理池化复用 NT 句柄，不可用自动回落 CPU 上传）、GPU 色转与多轨合成、`NV12`/`P010` 回读、零回读 Vulkan SwapChain（Timeline Semaphore 同步，支持 **HDR10 ST.2084 / scRGB 直通上屏** 与 `VK_EXT_hdr_metadata`）与显示器 ICC Profile 3D LUT 色彩管理。
  - **Linux（Vulkan / 嵌入式）**：NVDEC / VA-API（含 `VK_EXT_external_memory_dma_buf` 外部显存导入）/ V4L2 M2M 硬解、NVENC / VA-API / V4L2 M2M 硬编与 ALSA / PipeWire 动态加载音频输出。
  - **CPU 兜底**：提供 AVX2 / NEON SIMD 与 Scalar 完整实现，兼容无 GPU / 无头服务器环境。

### 5. 离线导出、抽帧与素材探测
- **离线导出（`YACutExporter`）、Preset 体系与响度归一化**：硬件编码优先（Apple VideoToolbox / Win NVENC·QSV·AMF·MF / Linux NVENC·VA-API·V4L2 M2M）+ `YACUT_ALLOW_GPL_CODECS` 许可分流软编（`SVT-AV1` / `OpenH264` / `libvpx-vp9` / `prores_ks` / 10-bit `libx265`）；支持 **MP4 / MOV（含 ProRes）/ MKV / WebM（VP9·AV1 + Opus）**、**带 Alpha 透明视频导出**（`preserve_alpha=true`：ProRes 4444 / 4444 XQ `.mov`、WebM/MKV VP9 Alpha `alpha_mode=1` + `BlockAdditional`、macOS VideoToolbox HEVC Alpha `'muxa'` / ProRes 4444，显式 Straight Alpha 反预乘）与纯音频 **M4A / MP3 / WAV（44B RIFF & 68B 多声道 `WAVEFORMATEXTENSIBLE`）** 导出；支持 10-bit HDR10/HLG 导出与 `mdcv`/`clli` 元数据写盘、全桌面 GPU `NV12`/`P010`/`P210` 零拷贝硬编直通（支持直接透传 ACES 2.0 / `.cube` `output_color_lut`）、同比例缩小导出自动降分辨率合成直通零拷贝与预览 `preview_scale` 降采样、**5 档 Workflow + 17 档短边自适应 Export Preset + `validate_preset_compatibility()` Preflight 校验**、**ITU-R BS.1770-4 / EBU R128 两遍响度归一化（`target_lufs`）+ 4× 过采样 True Peak 砖墙限幅（`true_peak_limit_dbtp`）**、运行中取消与 `.part` 临时文件原子重命名落盘。
- **感知、抽帧与音频分析（C++ API & `yacut-cli`）**：提供 `probe_media`（对外统一 `[0, duration)` 坐标系，暴露多音轨/字幕流/HDR & DV 元数据）、`YACutGrabber`（草稿多轨单帧/批量流水/异步抽帧与 Contact Sheet 网格拼图，支持 **PNG / JPEG / WebP（含 Alpha）/ BMP / YUV420P**）、轻量独立的 `MediaGrabber`（单视频免多轨开销抽帧、支持 `GrabTolerance` 容差短路与关键帧扫描导出）、`extract_audio` 音频提取，以及单遍流式 `analyze_media_audio`（ITU-R BS.1770-4 Integrated/Short-Term/Momentary LUFS + 4× True Peak dBTP + 波形峰值/RMS 包络 + 静音段区间检测）。
- **独立无头命令行工具（`yacut`）与 Draft v1 Schema 校验**：提供 `apps/yacut_cli`（构建选项 `YACUT_BUILD_CLI=ON`，输出 `yacut` / `yacut.exe`），统一 `--json` 信封（`{"ok", "command", "data" | "error"}`）、`export --json` JSON Lines 流式进度/结果事件与标准化退出码（`0` 成功 / `1` 运行时错误 / `2` 参数或 Preset 错误 / `3` 草稿或预检校验失败）；配套版本化 JSON Schema 2020-12（[docs/schema/draft.v1.schema.json](docs/schema/draft.v1.schema.json)）、人类与 AI Agent 指南（[docs/draft_v1_schema_guide.md](docs/draft_v1_schema_guide.md)）及纯 C++20 字段级校验器 `draft::validate_draft_json()`（JSON Pointer 路径错误定位与修复建议）。
- **文字渲染与字幕引擎全链路（Phase 1A + 1B）**：内置商用合规自包含字库栈（FreeType 2.14.3 FTL + HarfBuzz 15.2.0 Old MIT + SheenBidi v3.1.0 Apache-2.0 + libunibreak 8.0.1 Zlib + ThorVG COLRv1），零系统字体重依赖；支持 SRT / WebVTT / ASS / ASR 词级 JSON 解析序列化与自动断句、三段式草稿 L3/L2/L1 字体/富文本 `spans[]`/逐字动效 `animators[]` 与字体版权校验；实现两段式渲染架构——轨道文字经 `TextRenderOp`（`LayerSizingMode::native_size`、4-Pass 脏框光栅化、Multi-Outlet 局部 `.yafx` 挂接）进入线性工作空间任意 `layer`，字幕轨经 **Post-ODT Terminal Sink**（Vulkan `present.frag`/`readback.comp`、Metal `mf_present_fs`/`mf_export`、CPU `hal::blend_subtitle_overlay_cpu` 查表线性混合与 `YACutGrabber`）按 203 nits 显示光叠加，支持 `burn_in`（默认）/ `soft_mux` / `none` + 原子旁挂 `.srt`/`.vtt`/`.ass` 导出（详见 [docs/subtitle_and_font_design.md](docs/subtitle_and_font_design.md)，配套示例草稿 `tests/data/drafts/23–28`）。
- **桌面与 Linux 后端**：已落地 Windows（Vulkan / D3D11VA / MF / WIC / WASAPI）、macOS（Metal / VideoToolbox / AudioToolbox / ImageIO / CoreAudio）与 Linux（Vulkan / NVDEC·VA-API·V4L2 M2M / ALSA·PipeWire）后端及桌面预览程序。

---

## 未完成与规划中

以下列出尚未落地、以及上述大模块中**尚未 100% 完成**的缺口（完整阶段规划见 [docs/roadmap.md](docs/roadmap.md)，音视频/图形/色彩支持盘点与合规评估见 [docs/media_support_audit.md](docs/media_support_audit.md)，当前已知问题与缺口审计见 [docs/known_issues_2026-12-17.md](docs/known_issues_2026-12-17.md)）：

### 1. 色彩科学与渲染管线优化（HDR 闭环、直通预览、桌面端 ACES 2.0 / OCIO v2、素材级 IDT/色彩覆盖与反向分辨率推导均已落地，以下待补齐）
- **移动端精简相机 Log / ACES 后端**：当前 10-bit HDR 线性工作空间（`WorkingColorSpace::bt2020_hdr`）、HDR 显示器直通预览（macOS Metal EDR / Win·Linux Vulkan HDR10·scRGB）、`P010` / Apple IOSurface / Windows D3D11 / Linux DMA-BUF 零拷贝硬编导出与 `mdcv`/`clli` 写盘、`WorkingColorSpace::aces_cg` + Bradford CAT + 桌面端 OpenColorIO v2 + 素材级 `assets[id].idt` / `color_override` 与 `RenderPlan` 静态分桶反向分辨率推导均已落地；移动端当前采用轻量内置 Bradford CAT + `.cube` 后端（自动跳过 OCIO），后续按需内建无 OCIO 依赖的精简相机 Log 曲线与内置 RRT/ODT。

### 2. 特效、转场与 NLE 表现力（`.yafx` 转场全链路已落地，以下待补齐）
- **调节层、遮罩与音频特效链扩展（`adjustment` / `MaskApplyOp` / `clip.audio_effects[]`）**：`.yafx` Phase 1–5 转场全链路以及单片段 **`clip.effects[]` + `EffectOp`**（与 `TransitionOp` 共用 `execute_yafx_package` 多 Pass 执行器，附 `retro_prism.yafx` 与草稿 20）均已打通；待补齐 `MaskApplyOp` 跨轨遮罩、调节层（`adjustment`）与音频算子链 `clip.audio_effects[]`。
- **构图、文字模板、曲线变速与复合片段**：扩充更多内置/`.yafx` 转场与滤镜包；高阶文字模板包（底图动效 + Lua 编排）；曲线变速（`speed_curve` L2 积分 LUT）；复合片段（Compound Clip）。（注：单片段旋转/锚点/透明度/四边 UV 裁剪、水平垂直镜像 `flip_x`/`flip_y`、扩展混合模式 `screen`/`overlay`/`soft_light` + L1 `blend_mode` 以及轨道富文本/Post-ODT 字幕全链路已全端落地。）

### 3. 视觉抠像与运动跟踪（VFX & CV，未开始）
- **色度抠像与智能抠图（Chroma Key & Video Matting）**：支持绿幕/蓝幕色度抠像（含溢色抑制 Spill Suppression 与边缘羽化）以及基于视觉模型的人像/主体智能抠图（Alpha Matting）。
- **运动跟踪（Motion Tracking / Point & Planar Tracking）**：支持点跟踪与平面跟踪，实现贴纸、字幕、马赛克或局部特效随画面主体运动自动绑定。

### 4. 编解码与硬件加速（桌面与嵌入式 Linux 已落地，以下待补齐）
- **移动端与鸿蒙硬件编解码**：桌面端与嵌入式 Linux 已完成 Apple VideoToolbox（H.264/HEVC 8&10-bit/ProRes/AV1 探测 + Metal 零拷贝编解码）、Windows（D3D11VA + NVENC/QSV/AMF/MF + D3D11↔Vulkan 外部显存导入）、Linux（NVDEC/NVENC/VA-API 含 DMA-BUF↔Vulkan/V4L2 M2M）及 `YACUT_ALLOW_GPL_CODECS` 许可分流软编（SVT-AV1/OpenH264/`libvpx-vp9`/`prores_ks`）；Android（MediaCodec + `AHardwareBuffer`）、HarmonyOS（AVCodec Kit + `OH_NativeBuffer`）、iOS 实机验证及 Win/Linux 宿主机零拷贝回归待补齐。
- **极端脏素材回归**：真实手机录屏 VFR（变帧率）、损坏帧恢复、超长多段 Edit List 等持续压测加固。

### 5. 专业音频处理与语音智能（部分完成，以下待补齐）
- **语音识别与语音合成（STT / ASR & TTS）**：集成语音转文字（STT，含词级时间戳，支撑自动字幕生成与按文稿/语义剪辑）与文本转语音（TTS，支撑配音与旁白生成）。
- **专业音频 DSP**：零依赖纯 C++20 WSOLA **变速不变调（Time-Stretch / `clip.preserve_pitch`）**、**ITU-R BS.1770-4 响度归一化（LUFS 两遍导出 + 4× True Peak Limiter）**与 C1 Soft Limiter 均已落地；待补齐背景音乐自动闪避（Audio Ducking）、SIMD / `vDSP` 混音优化与独立音频处理 CLI。

### 6. 跨平台原生落地与高阶工程能力（未开始）
- **移动端与更多平台后端**：`platform/{ios,android,ohos}` 目前仅为目录与构建占位，需补齐各端原生音频（AudioUnit / AAudio / OHAudio）、Surface/渲染与硬编硬解实现；Linux 已落地硬编硬解（NVDEC/NVENC/VA-API/V4L2 M2M）与 ALSA/PipeWire 音频输出，Ubuntu 24.04（CMake 3.28 / GCC 13 / Clang 18 / FFmpeg 6）无头构建、单元/冒烟/Fuzz 测试、ASan+UBSan+LSan（`tests/lsan.supp`）、TSan（`tests/tsan.supp`）与 `clang-tidy-diff` 均已通过，仅余物理 Linux GPU/VA-API/NVDEC/V4L2/ALSA 硬件回归。
- **广色域 / HDR 直通与 ACES 2.0 色彩管理工作空间**：已落地工程级工作色彩空间 `EditorConfig::WorkingColorSpace`（`bt709_sdr` 默认 / `display_p3` / `bt2020_hdr` `RGBA16F` 线性 HDR 直通 + **`aces_cg` 强制 `RGBA16F` AP1 线性管线**）+ 桌面端 OpenColorIO v2（内置 ACES 2.0 Studio/CG 配置、外部 `.ocio`、Look 与 `.cube` 3D LUT 串联，ACEScct Log Shaper + 65³ 3D LUT GPU/CPU 管线）+ Metal EDR / Vulkan HDR10·scRGB 监视器直通预览 + 10-bit `P010` / Apple IOSurface 零拷贝 PQ·HLG 导出 + `mdcv`/`clli` 写盘；后续按需扩展调色节点级 `ACEScg ↔ ACEScct` 实时调色原语与移动端精简内置 Log/ODT。
- **高阶 NLE 工程能力**：增量编辑命令 API 与 Undo/Redo、4K/长 GOP 自动代理剪辑（Proxy Media）、导出断点续导、以及输出素材封面导出（外置封面图 / 容器内嵌 `attached_pic` 与各平台技术/安全区规范，设计详见 [docs/cover_export_design.md](docs/cover_export_design.md)）。

---

## 构建与测试

### 依赖

- 支持 **C++20** 的编译器（GCC 13+ / Clang 16+ / MSVC 19.36+，支持 MSVC `/W4 /WX` 零警告构建，Windows 本地可通过 `scripts/env/activate-msvc.ps1` 激活环境）
- **CMake >= 3.25**、**Ninja**
- **FFmpeg** 开发库
- **OpenColorIO v2**（可选，BSD-3；桌面端 `YACUT_ENABLE_OCIO=ON` 自动探测启用 ACES 2.0 与外部 `.ocio` 支持，未安装或 iOS/Android 移动端自动回落轻量内置色彩后端；发版预设默认开启 `YACUT_RELEASE_ASSERT_OCIO=ON` 强制校验）

### 预设、C++20 SDK 与质量门禁

- **CMakePresets.json（7 档预设）**：提供 `dev`、`release-agpl`、`release-commercial`（后两者启用 `YACUT_RELEASE_ASSERT_OCIO=ON`）、`asan-ubsan`、`tsan`、`fuzz` 与 `windows-msvc`，详见 [docs/delivery_and_release.md](docs/delivery_and_release.md)。
- **单目标 C++20 SDK（`YACut::yacut`）**：支持动态/静态库切换（`YACUT_BUILD_SHARED`，统一导出宏 `YACUT_API`），外部 CMake 工程可通过 `find_package(YACut CONFIG REQUIRED)` 链接 `YACut::yacut` 并调用 `yacut::register_default_backends()` 一键注册平台默认后端。
- **静态分析、重复率与 Sanitizer 门禁**：全仓 `clang-tidy` 零告警并接入 CI `clang-tidy-diff` 增量门禁；可选 CI `jscpd` 双门禁（`scripts/ci/jscpd-check.py`，仅扫 `src`、`min-lines=30` / `min-tokens=150`，全量阈值 **0.5%** + `--base` 变更行 **0 新增重复块**，无 Node.js 环境自动跳过并返回 0）；Linux 下 ASan+UBSan+LSan（`tests/lsan.supp`）、TSan（`tests/tsan.supp`）与 6 个 Fuzz 目标均已通过验证。

### 构建与运行

```bash
cmake -S . -B build/preview -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build/preview
```

运行单元测试（含核心单测与引擎压测套件）：

```bash
ctest --test-dir build/preview --output-on-failure
```

运行桌面预览（默认 30fps，支持 `--fps <n>`、`--size <宽x高>`、`--cpu`、`--hdr` 覆盖）：

```bash
# Windows（支持 `.yafx` 草稿 17–20、扩展混合模式+变速不变调草稿 21、音频倒放+1.5x变速不变调草稿 22）
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/10-preview-video-embedded-audio-720p.json
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/17-preview-yafx-burn-wipe-720p.json
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/18-preview-yafx-lua-burn-wipe-720p.json
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/19-preview-yafx-multipass-glow-720p.json
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/20-preview-yafx-clip-effect-720p.json
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/21-preview-blend-stretch-loudness-720p.json
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/22-preview-audio-reverse-stretch-720p.json

# macOS（示例：关键帧变换/裁剪/音量闪避预览草稿 14 / 15 / 16，`.yafx` 转场草稿 17 / 18 / 19，或单片段滤镜草稿 20）
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/14-preview-phase-b-transform-rotation-720p.json
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/17-preview-yafx-burn-wipe-720p.json
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/18-preview-yafx-lua-burn-wipe-720p.json
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/19-preview-yafx-multipass-glow-720p.json
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/20-preview-yafx-clip-effect-720p.json
```

快捷键：`Space` 播放/暂停、`S` 停止并回到开头、`R` 回到开头、`E` 后台导出 MP4（输出到 `exports/<文件名>_export.mp4`）、`M` 静音切换、`D` 打印当前时间点 `RenderPlan` 拓扑与素材/特效包路径、`Left/Right` 后退/前进 1s。

### 使用 `yacut` 无头 CLI（面向 AI Agent 与自动化流水线）

默认构建选项 `YACUT_BUILD_CLI=ON` 会同时生成独立的 `yacut` 可执行文件（`build/<dir>/apps/yacut_cli/yacut[.exe]`）。所有子命令均支持 `--json` 结构化输出，退出码约定为：`0`（成功）、`1`（运行时错误）、`2`（命令行参数或未知 Preset 错误）、`3`（草稿校验或 Preflight 兼容性失败）。

- **草稿契约与 AI 编写指南**：[docs/schema/draft.v1.schema.json](docs/schema/draft.v1.schema.json) · [docs/draft_v1_schema_guide.md](docs/draft_v1_schema_guide.md)

```bash
# 查看所有 Workflow / Export Preset
./build/host/apps/yacut_cli/yacut presets --json

# 探测音视频/图片元数据（展示宽高、旋转、HDR/DV 标签、多音轨/字幕流）
./build/host/apps/yacut_cli/yacut probe tests/data/media-720p/BigBuckBunny-720p-av.mp4 --json

# 单帧/区间/关键帧/Contact Sheet 视觉抽帧（支持原始素材或 draft.json）
./build/host/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o frame.png --at 500 --json
./build/host/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o sheet.jpg --contact-sheet 3x2 --json

# 提取音频（默认 16kHz 单声道 WAV 供 ASR/Whisper，或指定 .m4a / --preset）
./build/host/apps/yacut_cli/yacut extract-audio tests/data/media-720p/BigBuckBunny-720p-av.mp4 -o speech_16k.wav --json

# 单遍流式音频感知（ITU-R BS.1770-4 LUFS / 4x True Peak / 波形峰值 / 静音段）
./build/host/apps/yacut_cli/yacut audio analyze tests/data/media-720p/BigBuckBunny-720p-av.mp4 --silence-db -40 --min-silence-ms 300 --peak-ms 100 --json

# 离线字段级草稿校验 + Preset Preflight 兼容性检查（返回 JSON Pointer 路径与修复提示）
./build/host/apps/yacut_cli/yacut validate tests/data/drafts/10-preview-video-embedded-audio-720p.json --preset web_compat_h264 --json

# 离线渲染导出（--json 模式逐行输出 JSONL progress / result 事件）
./build/host/apps/yacut_cli/yacut export tests/data/drafts/10-preview-video-embedded-audio-720p.json -o out.mp4 --preset web_compat_h264 --json
```

### 性能基准测试与回归（Benchmarks）

仓库在 [`benchmarks/`](benchmarks/README.md) 下维护了长期演进的基准测试套件（`yacut_benchmark`）与按硬件 Profile 隔离的基线/历史记录体系，覆盖核心微基准、GPU 1080p 色转/回读与 ACES 2.0 65³ 3D LUT、Lottie 矢量渲染，以及端到端**播放（TTFF / Seek / 多轨 2s 上屏帧率与掉帧卡顿遥测）、Scrub（关键帧快拖 / 精确帧慢拖 / 120Hz 高频合并）、批量抽帧与离线导出**，并逐用例采集 **VSS / RSS / PSS / GPU Alloc** 内存水位：

```bash
# 构建 Release 基准测试（禁用预览窗口以减少无关目标）
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_BENCHMARKS=ON -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_DESKTOP_PREVIEW=OFF
cmake --build build/bench --target yacut_benchmark

# 运行全量基准并生成 JSON 快照，再与当前平台基线做 A/B 回归门禁对比
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal > build/bench/current.json
python3 benchmarks/scripts/compare_bench.py benchmarks/baselines/macos-arm64-m1max-metal.json build/bench/current.json
```

各版本演进指标、回归门禁判定标准及历史快照详见 [`benchmarks/README.md`](benchmarks/README.md) 与 [`benchmarks/reports/INDEX.md`](benchmarks/reports/INDEX.md)。

## 跨平台设计

目标覆盖 Windows、macOS、iOS、Android、Linux 与 HarmonyOS NEXT / OHOS（当前已落地 Windows / macOS / Linux 后端，移动端为架构预留与规划）。

## 许可证（Dual License · 临时）

> **说明**：本项目目前仍处于开发中。现阶段暂设以下临时双许可限制，一方面出于项目阶段性考量，**另一方面主要出于音视频编解码器许可证（如 `libx264` / `libx265` 的 GPL v2 传染边界、FFmpeg 的 LGPL 动态链接义务）与受专利保护编码标准（H.264 / HEVC / AAC / AC-3 等专利池）的合规考虑**，后续随项目成熟及依赖治理完善可能调整。

Copyright © 2026 **Jiang Huan**. All rights reserved.

本项目采用 **GNU AGPLv3 + 商业授权** 双重许可（`AGPL-3.0-or-later OR LicenseRef-YACut-Commercial`）：

- **开源使用（[`LICENSE`](LICENSE)）**：遵循 **GNU Affero General Public License v3.0 或更高版本**。个人、学习、科研及遵守 AGPLv3 义务（含网络 / SaaS 开源义务）的商业项目均可免费使用；开发/开源构建默认开启 `YACUT_ALLOW_GPL_CODECS=ON`。
- **商业闭源授权（[`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)）**：将本引擎集成到闭源桌面 / 移动端应用，或在闭源云端 / AI SaaS 中提供能力而不按 AGPLv3 开源上层代码时，需另行获取作者书面商业授权。商业闭源分发时**必须启用 `-DYACUT_ALLOW_GPL_CODECS=OFF` 并链接纯 LGPL FFmpeg 动态库**，优先使用操作系统原生/硬件编解码（由系统与设备承担标准专利授权），无 GPU 软编兜底走免专利且 Permissive 许可的 `SVT-AV1`（BSD-3）/ `libvpx`（BSD-3）/ `OpenH264`（BSD-2）；详见 [docs/media_format_support_matrix.md](docs/media_format_support_matrix.md) 与 [docs/video_encoding_plan.md](docs/video_encoding_plan.md)。
- **第三方开源致谢（Third-Party Attribution）**：
  - Portions of this software are copyright © 2026 The FreeType Project (www.freetype.org). All rights reserved.
