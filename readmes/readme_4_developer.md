# YACut for Developers (YACut SDK & Architecture)

> 返回首页：[简体中文 README](../README.md) · [English README](../README.en.md)

---

## 为什么选择 YACut SDK？ / Why YACut SDK?

**构建专业非线性剪辑软件、AI Native 剪辑客户端，或向 Agent App 提供本地剪辑能力：**

- **全端跨平台**：一套 C++20 引擎覆盖 macOS / Windows / Linux / iOS 15+ / Android 8.0+，统一渲染与播控接口，免去从零造轮子
- **编解码正确性**：覆盖主流容器与硬/软编解码，严格处理旋转元数据、Edit List、VFR 音画同步与商用许可合规回落
- **严肃颜色管理**：线性预乘工作空间，完整支持 10-bit HDR、BT.2390、ACES 2.0 / OCIO v2 与素材级 `.cube` IDT
- **脚本化特效系统**：`.yafx` 多 Pass GPU Shader + Lua 5.4 纯函数沙箱，支持声明式转场、滤镜、富文本字幕与关键帧动画
- **性能和生产级可靠**：零回读 GPU 预览、跟手 Scrub、60Hz 参数热更，以及锁屏 / 退后台 / Surface 重建自愈与后台导出断点续导
- **端上 AI 会话通道**：内置进程内 CLI 解释器（`yacut::cli` / `YACutCLI` / `YACutCliSession`），移动端 App 无需子进程即可原生接入 AI 剪辑

**Build desktop/mobile NLE apps, AI-native editing clients, or embed local editing into Agent apps:**

- **Full Cross-Platform**: One C++20 engine covering macOS / Windows / Linux / iOS 15+ / Android 8.0+, with unified rendering and playback APIs — no reinventing the wheel
- **Codec & Media Correctness**: Broad container and hardware/software codec support, strictly handling rotation metadata, Edit Lists, VFR A/V sync, and commercial-license-compliant fallbacks
- **Serious Color Management**: Linear premultiplied working space with full support for 10-bit HDR, BT.2390, ACES 2.0 / OCIO v2, and per-asset `.cube` IDT LUTs
- **Scriptable Effects System**: `.yafx` multi-pass GPU shaders + Lua 5.4 pure-function sandbox for declarative transitions, filters, rich-text subtitles, and keyframe animations
- **Performance & Production Reliability**: Zero-readback GPU preview, responsive scrubbing, 60 Hz live parameter hot-reloading, plus lock-screen / background / surface-recreation recovery and resumable background export
- **On-Device AI Session Channel**: Built-in in-process CLI interpreter (`yacut::cli` / `YACutCLI` / `YACutCliSession`), allowing mobile apps to integrate native AI editing without spawning subprocesses

---

## 整体架构与产物一览 / Architecture & Deliverables

```mermaid
flowchart LR
  subgraph Callers["Consumers / 接入方式"]
    A1["Desktop & Mobile NLE Apps<br/>传统 / AI Native 剪辑客户端"]
    A2["Desktop AI Agents<br/>(YACut-plugin / Skill)"]
    A3["Mobile Agent Apps<br/>移动端 Agent App"]
  end

  subgraph Deliverables["Deliverables / 交付产物"]
    SDK["YACut SDK<br/>C++20 / iOS XCFramework / Android AAR"]
    CLI["YACut CLI<br/>Standalone Headless yacut Binary"]
    DECK["YACut Review Deck<br/>Built-in Web Reviewer & Annotation Loop"]
  end

  subgraph Core["Unified YACut Engine Core / 统一引擎内核"]
    ENG["Declarative Draft · Multi-Track Compositor · HDR/ACES Color<br/>.yafx GPU Effects · Lua 5.4 + Skia · HW Codecs · Resumable Export"]
  end

  A1 --> SDK
  A2 --> CLI
  A2 -. "live hot-reload review" .-> DECK
  A3 --> SDK
  A3 -. "embedded review UI" .-> DECK
  SDK --> ENG
  CLI --> ENG
  DECK -.-> SDK

  classDef caller fill:#F6F7F9,stroke:#98A2B3,stroke-width:1.2px,color:#181A1F
  classDef deliverable fill:#FFF3F0,stroke:#EF5932,stroke-width:1.8px,color:#14161B
  classDef core fill:#C83228,stroke:#BF222B,stroke-width:2px,color:#FFFFFF

  class A1,A2,A3 caller
  class SDK,CLI,DECK deliverable
  class ENG core

  style Callers fill:transparent,stroke:#8B949E,stroke-width:1px
  style Deliverables fill:transparent,stroke:#EF5932,stroke-width:1.2px,stroke-dasharray:4 3
  style Core fill:transparent,stroke:#BF222B,stroke-width:1.4px
  linkStyle 5,6 stroke:#EF5932,stroke-width:2px
```

### 交付产物 / Deliverables

| 产物 / Deliverable | 交付形态与平台 / Artifacts & Platforms | 定位与核心用途 / Role & Capabilities | 状态 |
| :--- | :--- | :--- | :---: |
| **YACut SDK** | C++20 `YACut::yacut` · iOS `YACut.xcframework` · Android `:yacut-sdk` AAR（16KB 对齐） | **中文**：嵌入式全端剪辑引擎库：实时预览、离屏抽帧、导出续导、画布拾取、性能遥测与进程内 AI CLI 会话<br>**EN**: Embeddable cross-platform editing engine: real-time GPU preview, frame grabbing, resumable export, canvas picking, telemetry, and in-process AI CLI session | ✅ |
| **YACut CLI** | 独立无头命令行 `yacut` / `yacut.exe`（macOS / Windows / Linux） | **中文**：面向 AI Agent 与自动化流水线：素材探测、抽帧拼图、音频分析、字段级校验与 5 工作流 / 17 平台预设导出<br>**EN**: Built for AI Agents & automation: media probing, contact sheets, audio analysis, field-level validation, and 5 workflow / 17 platform export presets | ✅ |
| **YACut Review Deck** | 内置 `yacut preview` + `yacut preview-server` + 单文件 Web 审片壳 | **中文**：配合 AI 剪辑的轻量实时审片台：本地 GPU 合成 + 原生声卡主时钟、多轨缩略图/波形时间轴、画布点选/划圈/画框批注、15 语种 i18n、实时画幅比例/画质/倍速切换与离线导出弹窗（[需求文档](../docs/preview_reviewer_requirements.md)）<br>**EN**: Live local reviewer for AI editing loops: GPU compositing + native audio master clock, multi-track thumbnail/waveform timeline, canvas pin/lasso/rect annotations, 15-locale i18n, live aspect/resolution/speed controls, and offline Export Popover ([spec](../docs/preview_reviewer_requirements.md)) | ✅ |

---

## 进阶集成文档 / Integration Docs

- 交付与 CMake 集成 / Delivery & CMake Integration：[docs/delivery_and_release.md](../docs/delivery_and_release.md)
- iOS 工程与 XCFramework：[proj/iOS/README.md](../proj/iOS/README.md)
- Android 工程与 AAR：[proj/Android/README.md](../proj/Android/README.md)
- 草稿 Schema 规范 / Draft v1 Schema Guide：[docs/draft_v1_schema_guide.md](../docs/draft_v1_schema_guide.md)
- `.yafx` 特效与 Lua 5.4 设计：[docs/effect_package_design.md](../docs/effect_package_design.md)
