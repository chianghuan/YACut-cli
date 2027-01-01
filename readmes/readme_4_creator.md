# YACut for AI Agents & Creators (YACut CLI & Review Deck)

> 返回首页：[简体中文 README](../README.md) · [English README](../README.en.md)

---

## 为什么选择 YACut CLI & Plugin？ / Why YACut for AI Agents & Creators?

**桌面端以 Plugin 接入常用 AI Agent，移动端 Agent App 可直接集成到 App 内调用：**

- **Agent Plugin & Skill**：配套 MIT 插件仓 [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)（内置合并 [`YACut-craft`](https://github.com/chianghuan/YACut-craft) 审美护栏、六步导演 SOP、5 套行业模板与长片规模化手册），开箱接入 Antigravity / WorkBuddy / 豆包办公 / Claude Code / Cursor / Codex / Gemini CLI / Trae / OpenClaw 等 14 个主流本地 Agent 生态
- **自然语言交互**：配合常用 AI Agent 用对话完成看片、粗剪、花字字幕、调色转场与局部微调，声明式草稿可精准迭代、不推倒重来
- **音视频理解工具链**：集成 `probe` / Contact Sheet 抽帧 / 音频抽离与静音响度分析，帮助主流多模态大模型高效理解视频内容，大幅节约 Token
- **移动端本地剪辑**：通过 SDK 内嵌 CLI 会话直接在端上本地完成预览与导出，告别纯云端剪辑上传慢、弱网不可用与交互割裂的体验痛点
- **专业成片品质与正确性**：与专业客户端共用同一渲染引擎，原生保证色彩管理、音画同步、响度归一与多平台合规交付，告别脆弱的 `ffmpeg` 命令拼接
- **动态按需特效与转场**：基于声明式 `.yafx` 与 Lua 5.4 + Skia 脚本化架构，支持 AI 按需调整或动态生成任意特效、动态图表与转场，突破固定模板库限制

**Plug into desktop AI Agents via Plugins, or embed directly into mobile Agent apps:**

- **Agent Plugin & Skill**: Companion MIT-licensed [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin) (bundling [`YACut-craft`](https://github.com/chianghuan/YACut-craft) editorial guardrails, 6-step Director SOP, 5 industry templates, and long-form scaling playbook) for out-of-the-box integration with Antigravity / WorkBuddy / Doubao Office / Claude Code / Cursor / Codex / Gemini CLI / Trae / OpenClaw across 14 local Agent ecosystems
- **Natural-Language Editing**: Pair with your everyday AI Agent to review footage, rough-cut, style fancy titles and subtitles, grade, add transitions, and make surgical adjustments — declarative drafts iterate cleanly without starting over
- **Media-Understanding Toolchain**: Built-in `probe`, contact-sheet frame extraction, audio extraction, and loudness/silence analysis help mainstream multimodal LLMs understand video efficiently while significantly reducing token usage
- **On-Device Mobile Editing**: Run preview and export directly on-device via the SDK's embedded CLI session — avoiding slow cloud uploads, poor offline usability, and fragmented cloud-only editing experiences
- **Pro-Grade Quality & Correctness**: Shares the same rendering engine as native NLE clients, ensuring accurate color management, A/V sync, loudness normalization, and compliant multi-platform delivery — replacing brittle `ffmpeg` command stitching
- **Dynamic On-Demand Effects & Transitions**: Built on the declarative `.yafx` and Lua 5.4 + Skia scriptable architecture so AI can tune or dynamically generate arbitrary effects, animated data charts, and transitions on demand, breaking free from fixed template libraries

---

## YACut Review Deck 审片与批注闭环 / Live Review Deck Loop

在 **YACut Review Deck** 中实时播放多轨草稿、查看带波形的具名轨道时间轴、一键切换横竖屏画布比例与安全区、在画面或时间轴片段上直接批注，并点击「Apply Now / 马上修改」让 Agent 自动改草稿并热重载预览：

Inspect multi-track drafts live in **YACut Review Deck** with named tracks, real audio waveforms, instant aspect-ratio & safe-area switching, and direct canvas/timeline annotations that feed back into your AI Agent via "Apply Now":

<p>
  <img alt="YACut Review Deck — Multi-Track Coding Video Preview" src="../examples/indicator-2026-econ/review_deck_screenshot.jpg" width="760">
</p>

- 完整 Coding Video 实战示例 / Coding Video Showcase：[`examples/indicator-2026-econ/`](../examples/indicator-2026-econ/)
- 官方多平台插件仓 / Official Agent Plugin：[`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)
- 剪辑审美与导演手册 / Editorial Craft Guide：[`YACut-craft`](https://github.com/chianghuan/YACut-craft)
