<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./assets/brand/yacut-wordmark-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="./assets/brand/yacut-wordmark-light.svg">
    <img alt="YACut SDK & CLI" src="./assets/brand/yacut-wordmark-light.svg" height="54">
  </picture>
</p>

> 跨全端 C++20 音视频剪辑引擎 SDK 与面向 AI Agent 的无头剪辑工具链（Yet-Another Cut）

**简体中文** · [English](./README.en.md)

[![CI](https://github.com/chianghuan/YACut-cli/actions/workflows/ci.yml/badge.svg?branch=master)](https://github.com/chianghuan/YACut-cli/actions/workflows/ci.yml)
![Status](https://img.shields.io/badge/status-pre--1.0%20WIP-orange)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C)
![Platforms](https://img.shields.io/badge/platforms-macOS%20%7C%20Windows%20%7C%20Linux%20%7C%20iOS%2015%2B%20%7C%20Android%208%2B-blue)
[![License](https://img.shields.io/badge/license-AGPLv3%20%2F%20Commercial-informational)](LICENSE)

> [!NOTE]
> 当前处于 **Pre-1.0 活跃开发阶段**：核心引擎、全端后端与无头 CLI 已可从源码编译运行，但 SDK API 与草稿 Schema 仍可能演进；预编译二进制包、Homebrew / Scoop 分发与官方 Agent Plugin 正在准备中。

---

## 谁需要 YACut（Yet-Another Cut）？

- **创作者（Creators）**：用自然语言对话完成看片、粗剪、字幕排版与动态图表视频（Coding Video）创作，配合 Review Deck 实时审片批注与一键导出，告别繁琐复杂的传统剪辑界面。👉 查看 [**创作者指南（`readmes/readme_4_creator.md`）**](readmes/readme_4_creator.md)
- **开发者（YACut SDK）**：跨平台、全功能专业 NLE 多轨剪辑与脚本化特效引擎，助你快速构建桌面/移动剪辑软件或 AI Native 剪辑产品。👉 查看 [**开发者指南与整体架构（`readmes/readme_4_developer.md`）**](readmes/readme_4_developer.md)
- **AI Agent（YACut CLI & Plugin）**：面向 AI Agent 设计的无头剪辑工具链与审片闭环，以统一 `--json` 协议、声明式草稿与审美护栏赋能 Agent 实现稳定可靠的自然语言剪辑。👉 查看 [**Agent 安装与构建指南（`readmes/readme_4_agent.md`）**](readmes/readme_4_agent.md) · [**Agent 插件生态（`YACut-plugin`）**](https://github.com/chianghuan/YACut-plugin)

---

## 快速开始

### 如何安装

- **给人类**：直接告诉你的 AI Agent（WorkBuddy、豆包、Codex 等）：
  > **"帮我安装 `https://github.com/chianghuan/YACut-cli` 和 `https://github.com/chianghuan/YACut-plugin`"**
- **给 AI Agent**：直接前往 [**`readmes/readme_4_agent.md`**](readmes/readme_4_agent.md)（含依赖安装、源码构建与插件配置），跳过本页其余内容以节省 Token。

### 如何使用

安装完成后，告诉你的 AI Agent：
> **`/yacut 帮我创建一个工作区目录，构造一个基本的单素材草稿，拉起 yacut 插件。`**

之后想放哪些素材进去、怎么剪辑、加什么字幕或动效，直接和 AI 对话即可。

---

## Coding Video 实战示例：仅输入一段音频，由 AI 全自动代码生成成片

> 完整工程目录：[`examples/indicator-2026-econ/`](examples/indicator-2026-econ/) · 导出成片预览：[`draft_youtube_480p_sdr.mp4`](examples/indicator-2026-econ/draft_youtube_480p_sdr.mp4)（4m14s）

[![YACut Coding Video Showcase — 2026 Economy Indicator](examples/indicator-2026-econ/preview_keyframes.jpg)](examples/indicator-2026-econ/draft_youtube_480p_sdr.mp4)

这条 4 分 14 秒的数据科普视频**没有使用任何实拍视频画面素材**——唯一的原始输入文件就是一条英文经济播客语音 [`examples/indicator-2026-econ/media/indicator_audio.mp3`](examples/indicator-2026-econ/media/indicator_audio.mp3)（音频素材来源：[NPR *The Indicator from Planet Money*](https://www.npr.org/2026/12/23/nx-s1-6081278/oil-the-s-p-or-10-year-treasury-you-pick-the-indicator-of-the-year)，仅作技术演示用途）。工程中的声明式草稿（[`draft.json`](examples/indicator-2026-econ/draft.json)）、中英双语字幕（`subtitles/`）、所有动效图表脚本与矢量图标（`effects/`），均在 **Antigravity (AGY)** 中使用 **Gemini Neon** 配合 **YACut** 代码自动生成并实时多轨合成。

**在这个过程中，AI Agent 端到端完成了哪些工作？**
1. **分析音频**：调用 `yacut probe`、`yacut audio analyze` 检测时长、响度与静音边界，并完成精准时间轴转写与分句对时；
2. **提取信息与重组内容**：从原音频中提炼真实经济指标与核心论点（零编造数据），删繁就简重组为 5 幕结构化叙事，同步生成中英双语时间轴字幕（`zh.srt` / `en.srt`）；
3. **编写声明式草稿（`draft.json`）**：构建 6 条具名轨道（动态呼吸背景、主视觉图表、顶部栏目条、播客音轨、中/英双语字幕轨），配置分段剪辑、转场、软阴影字幕样式与音频淡入淡出；
4. **编写实时特效与图表代码（Lua 5.4 + Skia + SVG）**：从零编写 7 个纯文本特效包（呼吸感网格背景、双向发散对比柱图、三次贝塞尔桑基市值流图、收益率突破激光曲线、聚光灯总结卡片及光效转场）与 22 枚语义矢量 SVG 图标，全部在 YACut 引擎内实时渲染，并支持 `16:9 ↔ 9:16` 无变形等比适配；
5. **离线校验、抽帧自检与审片迭代**：自动运行 `yacut validate`、`yacut inspect-video` 检查构图与遮挡，并在 **YACut Review Deck** 中实时播放、根据自然语言反馈多轮打磨图表与动效后导出成片。

```bash
# 本地校验并导出该 Coding Video 示例（需已编译 yacut CLI）
./build/apps/yacut_cli/yacut validate examples/indicator-2026-econ/draft.json --resource-root examples/indicator-2026-econ --json
./build/apps/yacut_cli/yacut export examples/indicator-2026-econ/draft.json --resource-root examples/indicator-2026-econ -o indicator_1080p.mp4 --preset youtube_1080p_sdr --json
```

---

## 插件使用（YACut Review Deck 与对话式精修）

配合 [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin) 安装后，无需离开你常用的 AI Agent 对话界面即可完成「生成 → 实时预览 → 圈选批注 → 安全区核查 → 一键导出」完整剪辑闭环：

1. **与 Agent 肩并肩工作（Work Side by Side）**：左侧为 **Agent Session**，用 `/yacut` 直接对话下达剪辑指令（调整动效、节奏、字幕或构图）；右侧为 **YACut Review Deck**，实时同步渲染多轨画面、具名轨道与音频波形，边聊边看、即改即见：

   ![YACut Plugin — Agent Session & YACut Review Deck](assets/misc/plugin-review-deck-16x9.png)

2. **横竖屏一键切换与可视化批注闭环**：在 Review Deck 中一键切换 `16:9 ↔ 9:16` 画布比例，直接在画面区域（①）或时间轴片段（②）上标记批注，点击 **Apply Now** 或让 Agent 提取批注，自动读取坐标与时间戳、修改草稿并刷新画面：

   <p>
     <img alt="YACut Plugin — 9:16 Vertical Preview & Visual Review Notes" src="assets/misc/plugin-review-deck-9x16-notes.png" width="640">
   </p>

3. **安全区叠加与一键平台预设导出**：开启 **Safe Area** 可直观核查不同平台顶部 UI（`TOP UI`）、底部字幕/导航栏（`CAPTION / NAV`）与核心安全区（`SAFE ZONE`）是否遮挡主体；点击右上角 **Export** 即可按 YouTube 1080p/4K、TikTok/Reels/Shorts 9:16、ProRes 母带或纯音频（M4A/WAV）等预设一键导出成片：

   <p>
     <img alt="YACut Plugin — Safe Area Overlay & Quick Export Presets" src="assets/misc/plugin-review-deck-export-safearea.jpg" width="640">
   </p>

---

## 文档索引

| 分类 | 文档 |
| :--- | :--- |
| **快速上手与指南** | [Agent 安装与构建指南](readmes/readme_4_agent.md) · [创作者指南](readmes/readme_4_creator.md) · [开发者指南与架构](readmes/readme_4_developer.md) |
| **规划与发版** | [开发进度总览](readmes/readme_4_follower.md) · [下一阶段工作重点](docs/next_priorities.md) · [演进路线图](docs/roadmap.md) · [交付与发布](docs/delivery_and_release.md) · [工作流与导出预设](docs/workflow_and_export_presets.md) · [封面导出与平台规范](docs/cover_export_design.md) · [审片台需求（Review Deck）](docs/preview_reviewer_requirements.md) · [性能基准](benchmarks/README.md) |
| **端侧与可靠性** | [跨平台生命周期与断点续导](docs/lifecycle_and_recovery_design.md) · [iOS 工程与 SDK](proj/iOS/README.md) · [Android 工程与 SDK](proj/Android/README.md) |
| **草稿、特效与插件** | [草稿 Schema 与编写指南](docs/draft_v1_schema_guide.md) · [字幕与字体](docs/subtitle_and_font_design.md) · [特效资源包 `.yafx`](docs/effect_package_design.md) · [外部算法插件](docs/external_plugin_design.md) |
| **色彩、格式与合规** | [色彩管理](docs/color_management.md) · [高级调色](docs/advanced_color_grading_design.md) · [格式与合规矩阵](docs/media_format_support_matrix.md) · [算法与平台许可矩阵](docs/platform_av_algorithm_matrix.md) |

---

## 许可证（Dual License · 临时）

> **说明**：本项目处于开发中，当前双许可设置主要出于阶段性考量及音视频编解码器许可（GPL/LGPL 边界）与专利合规需要，后续可能随依赖治理完善调整。

Copyright © 2026 **Jiang Huan**. All rights reserved.

采用 **GNU AGPLv3 + 商业授权** 双重许可（`AGPL-3.0-or-later OR LicenseRef-YACut-Commercial`）：

- **开源使用（[`LICENSE`](LICENSE)）**：遵循 **GNU AGPLv3**，开发/开源构建默认开启 `YACUT_ALLOW_GPL_CODECS=ON`。
- **商业闭源授权（[`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)）**：集成到闭源桌面/移动端或闭源 SaaS 时需获取作者书面商业授权；商业闭源分发必须启用 `-DYACUT_ALLOW_GPL_CODECS=OFF` 并动态链接纯 LGPL FFmpeg（优先原生硬件编解码，软编兜底走 `SVT-AV1` / `libvpx` / `OpenH264`）。

---

## 反馈与联系

- **问题反馈与需求建议**：欢迎提交 [GitHub Issues](https://github.com/chianghuan/YACut-cli/issues)
- **参与贡献**：项目当前处于 Pre-1.0 快速演进期，建议先通过 Issue 讨论方案后再提交较大规模 PR
- **反馈邮箱**：[jianghuan419@gmail.com](mailto:jianghuan419@gmail.com)
