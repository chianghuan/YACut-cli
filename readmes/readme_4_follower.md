# YACut Development Status / 开发进度

> 返回首页：[简体中文 README](../README.md) · [English README](../README.en.md)
> 详细排期 / Detailed Planning：[演进路线图 / Roadmap](../docs/roadmap.md) · [下一阶段工作重点 / Next Priorities](../docs/next_priorities.md)

图例 / Legend：`✅ 已可用 / Available` · `🚧 开发中 / In Progress` · `⏳ 规划中 / Planned`

---

## 平台与产物 / Platforms & Deliverables

| 平台 / 产物 (Platform / Deliverable) | 状态 | 当前支持概况 / Current Coverage |
| :--- | :---: | :--- |
| **macOS**（SDK / CLI / Preview） | ✅ | **中文**：Metal 渲染、硬件编解码、10-bit HDR 预览、桌面预览程序<br>**EN**: Metal rendering, hardware codecs, 10-bit HDR preview, desktop preview app |
| **Windows**（SDK / CLI / Preview） | ✅ | **中文**：Vulkan 渲染、主流显卡硬件编解码、HDR 预览、桌面预览程序<br>**EN**: Vulkan rendering, hardware decode/encode, HDR preview, desktop preview app |
| **Linux**（SDK / CLI） | ✅ | **中文**：Vulkan 渲染、主流硬件编解码与无 GPU CPU 兜底（物理 GPU 深度回归进行中）<br>**EN**: Vulkan rendering, hardware codecs & headless CPU fallback (physical GPU regression in progress) |
| **iOS 15+**（SDK / Preview App） | ✅ | **中文**：`YACut.framework` / `xcframework`、Swift/ObjC 接口、内嵌 AI CLI、后台自愈与断点续导、预览 App<br>**EN**: `YACut.framework` / `xcframework`, Swift/ObjC APIs, embedded AI CLI, lifecycle recovery & resumable export, preview app |
| **Android 8.0+**（SDK / Preview App） | ✅ | **中文**：Kotlin AAR（16KB 对齐）、Vulkan + MediaCodec + AAudio 与纯 LGPL 软解回落、内嵌 AI CLI、预览 App<br>**EN**: Kotlin AAR (16 KB aligned), Vulkan + MediaCodec + AAudio with pure-LGPL fallback, embedded AI CLI, preview app |
| **Agent Plugin（[`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)）** | ✅ | **中文**：MIT 多平台插件仓：8 步统一剪辑 Skill（内置 `YACut-craft` 审美护栏/5 套行业模板 + 长片分窗与脚本组装手册）+ **YACut Review Deck** 审片闭环，覆盖 14 个纯 CLI 零 MCP 客户端与 Antigravity 右侧 `aux_pane` MCP App<br>**EN**: MIT multi-platform plugin repo: unified 8-step `yacut-editor` skill (bundling `YACut-craft` + 5 industry templates + long-form scaling playbook) + **YACut Review Deck** loop across 14 pure-CLI zero-MCP clients & Antigravity `aux_pane` MCP App |
| **Review Deck** | ✅ | **中文**：`yacut preview-server`（本地零依赖 HTTP/WS JPEG 帧流、原生音频主时钟、`--watch` 热重载、`hit_test` 对象拾取、标注截图持久化、画布比例一键切换、0.25x–4x 保音高倍速播放、具名轨道时间轴与真音频波形、智能自适应安全区与后台离线导出）+ 单文件 Web 审片壳与「马上修改」AI 闭环<br>**EN**: `yacut preview-server` (zero-dependency local HTTP/WS JPEG frame stream, native audio master clock, `--watch` hot reload, `hit_test` object picking, annotation snapshot persistence, canvas aspect switcher, 0.25x–4x pitch-preserving playback speed, named multi-track timeline with real audio waveforms, orientation-aware safe area, and background offline export) + single-file Web UI & "Apply Now" AI loop |
| **Beta 预编译包 / Homebrew & Scoop** | 🔥 最高优 / Top Priority | **中文**：跨平台 Beta Release 二进制打包与包管理器分发通道建设中（当前最高优目标）<br>**EN**: Cross-platform Beta release packaging and package-manager distribution channels in progress (#1 most urgent goal) |

---

## 核心能力 / Core Capabilities

| 能力域 / Capability Area | 状态 | 能力覆盖与当前进展 / Coverage & Progress |
| :--- | :---: | :--- |
| **多轨剪辑与声明式草稿**<br>Multi-Track Editing & Declarative Drafts | ✅ | **中文**：视频/音频/图片/动图/文字/字幕/程序化生成器多轨合成、具名轨道、关键帧与曲线、变速倒放、混合模式、画布点选与字段级草稿校验<br>**EN**: Video/audio/image/GIF/text/subtitle/generator compositing, named tracks, keyframes & easing curves, speed/reverse, blend modes, canvas picking, JSON Schema validation |
| **格式、编解码与矢量动效**<br>Formats, Codecs & Vector Motion | ✅ | **中文**：MP4/MOV/MKV/WebM、H.264/HEVC/AV1/VP9/ProRes、旋转与 Edit List 自动纠偏、SVG/Lottie/Lua 5.4 + Skia 矢量动效、带 Alpha 透明视频导出<br>**EN**: MP4/MOV/MKV/WebM, H.264/HEVC/AV1/VP9/ProRes, auto rotation & Edit List handling, SVG/Lottie/Lua 5.4 + Skia vector motion, alpha-channel video export |
| **色彩管理与 HDR**<br>Color Management & HDR | ✅ | **中文**：线性预乘工作空间、BT.709 / Display P3 / BT.2020 HDR（PQ/HLG）、ACES 2.0 / OCIO v2、素材级 `.cube` 3D LUT<br>**EN**: Linear premultiplied working space, BT.709 / Display P3 / BT.2020 HDR (PQ/HLG), ACES 2.0 / OCIO v2, per-asset `.cube` 3D LUTs |
| **文字与字幕**<br>Text & Subtitles | ✅ | **中文**：自包含商用合规字体栈、CJK/RTL/BiDi 混排、富文本局部样式与逐字动效、SRT/WebVTT/ASS 烧录与软封包<br>**EN**: Self-contained commercially compliant font stack, CJK/RTL/BiDi layout, rich-text spans & per-character animators, SRT/WebVTT/ASS burn-in & soft-mux |
| **脚本化特效与转场（`.yafx`）**<br>Scriptable Effects & Transitions | ✅ | **中文**：声明式转场、滤镜与生成器、跨平台多 Pass GPU Shader + Lua 5.4 沙箱、实时参数热更<br>**EN**: Declarative transitions, filters & generators, cross-platform multi-pass GPU shaders + Lua 5.4 sandbox, real-time parameter hot updates |
| **音频处理与分析**<br>Audio Processing & Analysis | ✅ | **中文**：Signalsmith Stretch 保音高变速（0.1x–8.0x）、两遍 LUFS 响度归一、True Peak 限幅、流式静音/响度/波形分析（🚧 自动闪避 Ducking、RF64 大文件开发中）<br>**EN**: Signalsmith Stretch pitch-preserving time-stretch (0.1x–8.0x), 2-pass LUFS normalization, True Peak limiting, streaming silence/loudness/waveform analysis (🚧 Auto Ducking & RF64 in progress) |
| **端上可靠性与断点续导**<br>On-Device Reliability & Resumable Export | ✅ | **中文**：锁屏/退后台/Surface 重建与 GPU 重置全链路自愈、后台导出分段断点无损续导（带草稿与素材指纹校验）<br>**EN**: End-to-end recovery across lock-screen, backgrounding, surface recreation & GPU resets; lossless segment-checkpoint resumable export with draft/asset fingerprinting |
| **无头 CLI 与端上 AI 会话**<br>Headless CLI & On-Device AI Session | ✅ | **中文**：素材探测、抽帧拼图、音频抽离分析、校验、5 档工作流 + 17 档平台预设导出，统一 `--json` 协议；移动端内置进程内会话<br>**EN**: Probe, contact-sheet extraction, audio extraction/analysis, validation, 5 workflow + 17 platform presets with `--json`; in-process mobile session |
| **高阶调色与视觉智能**<br>Advanced Grading & Visual Intelligence | 🚧 | **中文**：跨轨遮罩、调节层、曲线变速、复合片段、曲线/色阶/参考帧配色、色度抠像、AI 抠图与运动跟踪、STT/TTS<br>**EN**: Track Matte, Adjustment Layers, speed curves, Compound Clips, curves/levels/Shot Match, Chroma Key, AI matting & motion tracking, STT/TTS |
| **外部算法插件与工程进阶**<br>External Plugins & Pro Workflows | ⏳ | **中文**：第三方/自研音视频算法插件接入、增量编辑 Undo/Redo API、代理剪辑（Proxy Media）<br>**EN**: Custom/third-party video & audio processor plugins, incremental Undo/Redo editing API, Proxy Media |
