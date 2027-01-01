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

**开发者（YACut SDK）—— 构建专业非线性剪辑软件、AI Native 剪辑客户端，或向 Agent App 提供本地剪辑能力**
- **全端跨平台**：一套 C++20 引擎覆盖 macOS / Windows / Linux / iOS 15+ / Android 8.0+，统一渲染与播控接口，免去从零造轮子
- **编解码正确性**：覆盖主流容器与硬/软编解码，严格处理旋转元数据、Edit List、VFR 音画同步与商用许可合规回落
- **严肃颜色管理**：线性预乘工作空间，完整支持 10-bit HDR、BT.2390、ACES 2.0 / OCIO v2 与素材级 `.cube` IDT
- **脚本化特效系统**：`.yafx` 多 Pass GPU Shader + Lua 5.4 纯函数沙箱，支持声明式转场、滤镜、富文本字幕与关键帧动画
- **性能和生产级可靠**：零回读 GPU 预览、跟手 Scrub、60Hz 参数热更，以及锁屏 / 退后台 / Surface 重建自愈与后台导出断点续导
- **端上 AI 会话通道**：内置进程内 CLI 解释器（`yacut::cli` / `YACutCLI` / `YACutCliSession`），移动端 App 无需子进程即可原生接入 AI 剪辑

**AI Agent 与剪辑用户（YACut CLI）—— 桌面端以 Plugin 接入常用 Agent，移动端 Agent App 可直接集成到 App 内调用**
- **Agent Plugin & Skill**：配套 MIT 插件仓 [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)（内置合并 [`YACut-craft`](https://github.com/chianghuan/YACut-craft) 审美护栏、六步导演 SOP、5 套行业模板与长片规模化手册），开箱接入 Antigravity / WorkBuddy / 豆包办公 / Claude Code / Cursor / Codex / Gemini CLI / Trae / OpenClaw 等 14 个主流本地 Agent 生态
- **自然语言交互**：配合常用 AI Agent 用对话完成看片、粗剪、花字字幕、调色转场与局部微调，声明式草稿可精准迭代、不推倒重来
- **音视频理解工具链**：集成 `probe` / Contact Sheet 抽帧 / 音频抽离与静音响度分析，帮助主流多模态大模型高效理解视频内容，大幅节约 Token
- **移动端本地剪辑**：通过 SDK 内嵌 CLI 会话直接在端上本地完成预览与导出，告别纯云端剪辑上传慢、弱网不可用与交互割裂的体验痛点
- **专业成片品质与正确性**：与专业客户端共用同一渲染引擎，原生保证色彩管理、音画同步、响度归一与多平台合规交付，告别脆弱的 `ffmpeg` 命令拼接
- **动态按需特效与转场**：基于声明式 `.yafx` 脚本化架构，支持 AI 按需调整或动态生成任意特效与转场，突破固定模板库限制

---

## Coding Video 实战示例：仅输入一段音频，由 AI 全自动代码生成成片

> 完整工程目录：[`examples/indicator-2026-econ/`](examples/indicator-2026-econ/) · 导出成片预览：[`draft_youtube_480p_sdr.mp4`](examples/indicator-2026-econ/draft_youtube_480p_sdr.mp4)（4m14s）

[![YACut Coding Video Showcase — 2026 Economy Indicator](examples/indicator-2026-econ/preview_keyframes.jpg)](examples/indicator-2026-econ/draft_youtube_480p_sdr.mp4)

<p>
  <img alt="YACut Review Deck — Multi-Track Coding Video Preview" src="examples/indicator-2026-econ/review_deck_screenshot.jpg" width="760">
</p>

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

## 整体架构与产物一览

```mermaid
flowchart LR
  subgraph Callers["接入方式"]
    A1["传统 / AI Native 剪辑客户端"]
    A2["桌面 AI Agent<br/>(YACut-plugin / Skill)"]
    A3["移动端 Agent App"]
  end

  subgraph Deliverables["交付产物"]
    SDK["YACut SDK<br/>C++20 / iOS XCFramework / Android AAR"]
    CLI["YACut CLI<br/>独立无头可执行程序 yacut"]
    DECK["YACut Review Deck<br/>内置 Web 审片台 & 标注反馈闭环"]
  end

  subgraph Core["YACut 统一引擎内核"]
    ENG["声明式草稿 · 多轨合成 · 严肃色彩(HDR/ACES)<br/>.yafx GPU特效 · 文字字幕 · 硬件编解码 · 断点续导"]
  end

  A1 --> SDK
  A2 --> CLI
  A2 -. "热重载审片" .-> DECK
  A3 --> SDK
  A3 -. "内嵌审片组件" .-> DECK
  SDK --> ENG
  CLI --> ENG
  DECK -.-> SDK

  classDef caller fill:#F6F7F9,stroke:#98A2B3,stroke-width:1.2px,color:#181A1F
  classDef deliverable fill:#FFF3F0,stroke:#EF5932,stroke-width:1.8px,color:#14161B
  classDef planned fill:#F6F7F9,stroke:#98A2B3,stroke-width:1.2px,stroke-dasharray:5 4,color:#475467
  classDef core fill:#C83228,stroke:#BF222B,stroke-width:2px,color:#FFFFFF

  class A1,A2,A3 caller
  class SDK,CLI,DECK deliverable
  class ENG core

  style Callers fill:transparent,stroke:#8B949E,stroke-width:1px
  style Deliverables fill:transparent,stroke:#EF5932,stroke-width:1.2px,stroke-dasharray:4 3
  style Core fill:transparent,stroke:#BF222B,stroke-width:1.4px
  linkStyle 5,6 stroke:#EF5932,stroke-width:2px
```

| 产物 | 交付形态与平台 | 定位与核心用途 | 状态 |
| :--- | :--- | :--- | :---: |
| **YACut SDK** | C++20 `YACut::yacut` · iOS `YACut.xcframework` · Android `:yacut-sdk` AAR（16KB 对齐） | 嵌入式全端剪辑引擎库：实时预览、离屏抽帧、导出续导、画布拾取、性能遥测与进程内 AI CLI 会话 | ✅ |
| **YACut CLI** | 独立无头命令行 `yacut` / `yacut.exe`（macOS / Windows / Linux） | 面向 AI Agent 与自动化流水线：素材探测、抽帧拼图、音频分析、字段级校验与 5 工作流 / 17 平台预设导出 | ✅ |
| **YACut Review Deck** | 内置 `yacut preview`（`open` / `notes` / `clear-notes` / `status` / `stop`）+ `yacut preview-server` + 跨平台 Web 审片壳 | 配合 AI 剪辑的轻量实时审片台：本地 GPU 合成 + 原生声卡主时钟、多轨缩略图时间轴（`MediaGrabber` + L1/L2 缓存、可调高度、10ms 缩放、点选片段/特效/转场批注）、画布点选/闭合划圈/画框标注、15 语种 i18n（含区域平台预设与 RTL）、实时预览分辨率/帧率切换、离线导出弹窗（含 ProRes 默认 SRT 旁挂字幕）与音量控制；WorkBuddy / 豆包办公等通用 Agent 纯 CLI 零 MCP 驱动，Antigravity 原生右侧 `aux_pane` MCP App 驱动（[需求文档](docs/preview_reviewer_requirements.md)） | ✅ |

---

## 快速开始（Quickstart）

### 1. 安装依赖并从源码构建

需要 **C++20** 编译器（Clang 16+ / GCC 13+ / MSVC 19.36+）、**CMake >= 3.25**、**Ninja**、**FFmpeg** 开发库（桌面端可选 **OpenColorIO v2** 开启 ACES 2.0）。

<details>
<summary>各平台依赖安装命令（点击展开）</summary>

```bash
# macOS (Homebrew)
brew install cmake ninja pkg-config ffmpeg opencolorio

# Ubuntu / Debian
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
  libavformat-dev libavcodec-dev libavutil-dev libswresample-dev libswscale-dev \
  libopencolorio-dev libvulkan-dev glslang-tools libasound2-dev
```

</details>

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build
```

### 2. 30 秒跑通 CLI 闭环（探测 → 校验 → 导出）

```bash
# 1) 查看素材元数据（分辨率、帧率、旋转、HDR 色彩、音轨）
./build/apps/yacut_cli/yacut probe tests/data/media-720p/BigBuckBunny-720p-av.mp4 --json

# 2) 校验声明式草稿与导出预设兼容性
./build/apps/yacut_cli/yacut validate tests/data/drafts/10-preview-video-embedded-audio-720p.json --preset youtube_1080p_sdr --json

# 3) 离线导出成片（JSONL 流式输出进度）
./build/apps/yacut_cli/yacut export tests/data/drafts/10-preview-video-embedded-audio-720p.json -o out.mp4 --preset youtube_1080p_sdr --json
```

<details>
<summary>最小声明式草稿（<code>draft.json</code>）与 SDK 内嵌调用示例</summary>

```json
{
  "version": 1,
  "canvas": { "width": 1280, "height": 720 },
  "assets": {
    "v1": { "path": "BigBuckBunny-720p-av.mp4" }
  },
  "tracks": [
    {
      "id": "main",
      "kind": "video",
      "clips": [
        {
          "id": "c1", "type": "video", "asset": "v1", "layer": 0,
          "timeline": { "start": 0, "end": 5000 },
          "source": { "in": 0 }
        }
      ]
    }
  ]
}
```

```cpp
// 在移动端 / 桌面端 App 进程内直接执行同协议 CLI 会话（无需子进程）
yacut::cli::CliSession session({.working_dir = workspace, .sandbox_root = workspace, .default_json = true});
auto res = session.run_command("export draft.json -o out.mp4 --preset youtube_1080p_sdr");
```

</details>

### 3. 启动实时预览（桌面 / iOS / Android）

```bash
# macOS 桌面预览（Windows 为 build/apps/windows_preview/yacut_windows_preview.exe）
./build/apps/macos_preview/yacut_macos_preview tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json

# iOS 15+ 模拟器预览 App（或直接打开 proj/iOS/YACut.xcworkspace）
./scripts/ios/build-ios-preview.sh --sim --run

# Android 8.0+ 预览 App（或直接用 Android Studio 打开 proj/Android）
./scripts/android/build-android-preview.sh --run
```

---

## 开发进度

图例：`✅ 已可用` · `🚧 开发中` · `⏳ 规划中`（详细排期见 [演进路线图](docs/roadmap.md) 与 [下一阶段工作重点](docs/next_priorities.md)）

### 平台与产物

| 平台 / 产物 | 状态 | 当前支持概况 |
| :--- | :---: | :--- |
| **macOS**（SDK / CLI / 预览） | ✅ | Metal 渲染、硬件编解码、10-bit HDR 预览、桌面预览程序 |
| **Windows**（SDK / CLI / 预览） | ✅ | Vulkan 渲染、主流显卡硬件编解码、HDR 预览、桌面预览程序 |
| **Linux**（SDK / CLI） | ✅ | Vulkan 渲染、主流硬件编解码与无 GPU CPU 兜底（物理 GPU 深度回归进行中） |
| **iOS 15+**（SDK / 预览 App） | ✅ | `YACut.framework` / `xcframework`、Swift/ObjC 接口、内嵌 AI CLI、后台自愈与断点续导、预览 App |
| **Android 8.0+**（SDK / 预览 App） | ✅ | Kotlin AAR（16KB 对齐）、Vulkan + MediaCodec + AAudio 与纯 LGPL 软解回落、内嵌 AI CLI、预览 App |
| **Agent Plugin（[`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)）** | ✅ | MIT 多平台插件仓：8 步统一剪辑 Skill（内置 `YACut-craft` 审美护栏/5 套行业模板 + 长片分窗与脚本组装手册）+ **YACut Review Deck** 审片闭环，覆盖 14 个纯 CLI 零 MCP 客户端与 Antigravity 右侧 `aux_pane` MCP App（各商店上架准备中） |
| **Review Deck（轻量审片台）** | ✅ | `yacut preview-server`（本地零依赖 HTTP/WS JPEG 帧流 + 原生音频主时钟 + `MediaGrabber` L1/L2 缩略图缓存 + `GET /api/waveform` 真实音频波形 + WS `get_clip_bounds` OBB 选框查询 + 轨道 `guide`/`matte` 元数据 + 后台离线导出）+ 单文件 Web 审片壳：多轨缩略图与波形时间轴（悬停 OBB 选框、蒙版/引导轨徽标与溯源高亮、可调高度、10ms 缩放、片段/特效/转场点击批注）、画布点选/闭合划圈/画框标注、15 语种 i18n（区域平台预设 + RTL）、实时预览分辨率/帧率切换、离线导出弹窗（一级 120fps 选项 + 字幕旁挂）、音量控制、画布工具预留槽位（比例/背景/封面）与「马上修改」AI 闭环（🚧 `--watch` 文件监听、画布 `hit_test` 对象拾取与 A/B 对比待补齐） |
| **Beta 预编译包 / Homebrew & Scoop** | 🔥 最高优 | 跨平台 Beta Release 二进制打包与包管理器分发通道建设中（当前最高优目标） |

### 核心能力

| 能力域 | 状态 | 能力覆盖与当前进展 |
| :--- | :---: | :--- |
| **多轨剪辑与声明式草稿** | ✅ | 视频/音频/图片/动图/文字/字幕多轨合成、关键帧与曲线、变速倒放、混合模式、画布点选与字段级草稿校验 |
| **格式、编解码与矢量动效** | ✅ | MP4/MOV/MKV/WebM、H.264/HEVC/AV1/VP9/ProRes、旋转与 Edit List 自动纠偏、SVG/Lottie 矢量动效、带 Alpha 透明视频导出 |
| **色彩管理与 HDR** | ✅ | 线性预乘工作空间、BT.709 / Display P3 / BT.2020 HDR（PQ/HLG）、ACES 2.0 / OCIO v2、素材级 `.cube` 3D LUT |
| **文字与字幕** | ✅ | 自包含商用合规字体栈、CJK/RTL/BiDi 混排、富文本局部样式与逐字动效、SRT/WebVTT/ASS 烧录与软封包 |
| **脚本化特效与转场（`.yafx`）** | ✅ | 声明式转场与滤镜、跨平台多 Pass GPU Shader + Lua 5.4 沙箱、实时参数热更 |
| **音频处理与分析** | ✅ | 变速不变调、两遍 LUFS 响度归一、True Peak 限幅、流式静音/响度/波形分析（🚧 自动闪避 Ducking、RF64 大文件开发中） |
| **端上可靠性与断点续导** | ✅ | 锁屏/退后台/Surface 重建与 GPU 重置全链路自愈、后台导出分段断点无损续导（带草稿与素材指纹校验） |
| **无头 CLI 与端上 AI 会话** | ✅ | 素材探测、抽帧拼图、音频抽离分析、校验、5 档工作流 + 17 档平台预设导出，统一 `--json` 协议；移动端内置进程内会话 |
| **运行时动态特效生成** | 🚧 | 支持 AI 按需实时编写特效代码并在进程内编译生效，配套特效校验与打包工具链 |
| **高阶调色与视觉智能** | 🚧 | 跨轨遮罩、调节层、曲线变速、复合片段、曲线/色阶/参考帧配色、色度抠像、AI 抠图与运动跟踪、STT/TTS |
| **外部算法插件与工程进阶** | ⏳ | 第三方/自研音视频算法插件接入、增量编辑 Undo/Redo API、代理剪辑（Proxy Media） |

---

## 更多构建与命令参考

### 测试、预设与 SDK 集成
- 运行全套测试：`ctest --test-dir build --output-on-failure`
- 内置 `CMakePresets.json` 预设（`dev` / `release-agpl` / `release-commercial` / `asan-ubsan` / `tsan` / `fuzz` / `windows-msvc` / `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`），C++20 接入方可通过 `find_package(YACut CONFIG REQUIRED)` 链接 `YACut::yacut`，详见 [docs/delivery_and_release.md](docs/delivery_and_release.md)。
- 桌面预览快捷键：`Space` 播放/暂停、`S` 停止回开头、`R` 回开头、`E` 后台导出 MP4、`M` 静音、`D` 打印当前渲染计划、`Left/Right` 后退/前进 1s。

### iOS & Android 分发构建

```bash
# iOS：打包双切片分发版 YACut.xcframework（详见 proj/iOS/README.md）
./scripts/ios/build-ios-preview.sh --xcframework --release

# Android：打包分发版 :yacut-sdk Release AAR（16KB 页对齐，详见 proj/Android/README.md）
./scripts/android/build-android-preview.sh --sdk-only --release
```

### `yacut` CLI 常用命令

所有子命令支持 `--json` 结构化输出，退出码：`0` 成功 / `1` 运行时错误 / `2` 参数或预设错误 / `3` 草稿或预检校验失败 / `4` 已取消。

```bash
# 环境自查与预设列表
./build/apps/yacut_cli/yacut doctor --json
./build/apps/yacut_cli/yacut presets --json

# 抽帧拼图（Contact Sheet）供多模态大模型看片
./build/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o sheet.jpg --contact-sheet 3x2 --json

# 抽离 16kHz 音频（供 ASR）与静音/响度分析
./build/apps/yacut_cli/yacut extract-audio tests/data/media-720p/BigBuckBunny-720p-av.mp4 -o speech_16k.wav --json
./build/apps/yacut_cli/yacut audio analyze tests/data/media-720p/BigBuckBunny-720p-av.mp4 --silence-db -40 --min-silence-ms 300 --json

# 启动内置 Web 审片台后端（供 YACut-plugin MCP Bridge 或独立浏览器实时预览）
./build/apps/yacut_cli/yacut preview-server --draft draft.json --static-html preview.html --idle-timeout-sec 60
```

### 性能基准测试

```bash
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_BENCHMARKS=ON -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_DESKTOP_PREVIEW=OFF
cmake --build build/bench --target yacut_benchmark
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal > build/bench/current.json
python3 benchmarks/scripts/compare_bench.py benchmarks/baselines/macos-arm64-m1max-metal.json build/bench/current.json
```

---

## 文档索引

| 分类 | 文档 |
| :--- | :--- |
| **规划与发版** | [下一阶段工作重点](docs/next_priorities.md) · [演进路线图](docs/roadmap.md) · [交付与发布](docs/delivery_and_release.md) · [工作流与导出预设](docs/workflow_and_export_presets.md) · [封面导出与平台规范](docs/cover_export_design.md) · [审片台需求（Review Deck）](docs/preview_reviewer_requirements.md) · [性能基准](benchmarks/README.md) |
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
