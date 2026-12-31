# YACut.CLI 下一阶段工作重点（Next Priorities）

> **基线日期**：2026-12-31（基于 `master` 最新基线 `41f8010`，已完成桌面/iOS/Android 五端主力原生底座（鸿蒙 OHOS 已有初期代码，现置为 **Pending** 暂不排期）、色彩科学、文字字幕 Phase 1A/1B、`.yafx` 多 Pass GPU 特效、**`MaskApplyOp` 跨轨蒙版/引导轨/调节层 + Lua/Skia `graphic` 程序化矢量生成器与多输出端口管线**、**`inspect-video` 视觉叠层/安全区/洋葱皮/场景切分 + `audio analyze` BPM/鼓点/Drop 检测与草稿级波形诊断**、生命周期恢复 Phase 1–4、断点无损续导、SDK 内嵌 CLI 解释器（含 `cmd_info.cpp` 顶层 `yacut --help` 全量对齐）、**YACut Review Deck（多轨缩略图时间轴 / WS `get_clip_bounds` 悬停 OBB 选框 / 轨道 `guide`·`matte` 元数据 / `GET /api/waveform` 真实音频波形 / 15 语种 i18n / 实时预览画质切换 / 后台离线导出弹窗含 120fps）+ `yacut preview` 纯 CLI 审片闭环**，以及三件套生态 `YACut-cli` / `YACut-plugin`（`scripts/check-skills.mjs` 0 错 0 警，总 Skill 体积从 `194.9 KiB` 压缩至 `138.63 KiB`） / `YACut-craft`）
> **里程碑目标（Milestone Goal）**：🔥 **发布 YACut Beta 版本**——完成下表全部剩余 **P0 + P1** 工作项即达成 Beta 发布门槛（Beta 发布是整体里程碑目标，而非单一工作项）。
> **关联文档**：[roadmap.md](roadmap.md)、[decode_session_audit.md](decode_session_audit.md)、[decode_session_refactor_design.md](decode_session_refactor_design.md)、[advanced_color_grading_design.md](advanced_color_grading_design.md)、[platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md)、[external_plugin_design.md](external_plugin_design.md)、[draft_v1_schema_guide.md](draft_v1_schema_guide.md)、[effect_package_design.md](effect_package_design.md)、[preview_reviewer_requirements.md](preview_reviewer_requirements.md)、[motion_graphics_and_remotion_research.md](motion_graphics_and_remotion_research.md)

---

## 剩余 P0–P1 汇总执行表（由清晰容易 → 难排序）

> 仅列出达成 **Beta 发布目标** 仍待完成的 P0 / P1 实质工作项；已完成项见下方「优先级总览」中的 `✅` 标记。

| 序号 | 优先级 | 难度 / 清晰度 | 工作项 | 核心内容 / 落点 |
| :---: | :---: | :--- | :--- | :--- |
| 1 | **P1** | ★★☆☆☆ 清晰（前后端小闭环） | Review Deck 画布 `hit_test` 拾取与视觉批注快照 | 接通已有 `editor_->hit_test()` 绑定 `clip_id` 便签；画框/套索批注自动落盘带笔迹 PNG（`annotated_image_path`）供 VLM 读图（P1-3） |
| 2 | **P1** | ★★☆☆☆ 清晰（桌面/Web 交互） | Review Deck `--watch` 热重载、A/B 对比、安全区与画布工具 | 文件变更防抖热更（保留播放头 + 容错 HUD）、修改前后 A/B 对比、平台安全区叠层、接通画幅比例/背景/封面预留槽位（P1-3） |
| 3 | **P1** | ★★☆☆☆ 清晰（资产制作） | ✅ 随包外部 `.yafx` 通用特效库扩充（已落地） | 18 个官方随包 `.yafx`（按 `builtin/` 2 + `filters/` 6 + `transitions/` 7 + `generators/` 3 分类，源码独立放 `assets/effects_src/`）+ `effect inspect`/`effect list` + `validate` `EFFECT_KIND_MISMATCH`/`UNKNOWN_EFFECT_ARG` 强校验均已合入并通过 `effect check`（P1-8） |
| 4 | **P0** | ★★★☆☆ 中等（工程/流程） | 跨平台预编译分发、端到端评测与市场提审 | 构建 macOS/Windows/Linux 预编译包（GitHub Releases / Homebrew / Scoop，顺手从 `kCommandReferenceMarkdown` 自动生成 `yacut.1` man page）、补齐 `examples/` 复现套件、Agent 端到端评测与各商店上架（P0-1） |
| 5 | **P1** | ★★★☆☆ 中等（架构设计） | 增量编辑命令 API 与 Undo/Redo 历史栈 | 落地结构化 L1/L2 增量编辑命令接口与可回溯 Undo/Redo 栈，兼顾交互式宿主与 AI 多轮安全回滚（P1-10） |
| 6 | **P0** | ★★★★☆ 较难（底层并发） | `RealClipDecodeSession` 分层状态机重构 | 按 [decode_session_refactor_design.md](decode_session_refactor_design.md) 实施 1 主 + 2 子状态机、5 桶线程归属与逐帧元数据，根治 `DS/EB/CB` 并发与 UAF 隐患（P0-3） |
| 7 | **P1** | ★★★★☆ 较难（算法/GPU 管线） | 🟡 高阶色彩科学调色与绿/蓝幕 Chroma Key（`color_grade`、`clahe` 与 Chroma Key 已落地 / 待 RGB 曲线与示波器） | 已落地 `builtin/chroma_key.yafx`、`builtin/levels.yafx`、统一单 Pass `builtin: "color_grade"`（可选线性 WB + ACEScct Log Levels + 预烘焙 `.cube` Look 3D LUT，覆盖 Metal/Vulkan/CPU 与零开销短接）、确定性零回读 `builtin: "clahe"`（Metal/Vulkan Compute+Frag + CPU ACEScct Log 分块直方图与全局混合防呼吸去雾）、`yacut color analyze`（Log/ACEScct 曝光白平衡、2-Pass 切镜防闪烁 `--keyframes`、绿/蓝幕吸色 `--chroma-key`）及 `yacut color match`（1D 正则化 L-CDF + 3-Zone 亮度分段 Oklab 迁移导出 `.cube`）；剩余 RGB 曲线与 Review Deck 示波器（P1-5） |
| 8 | **P1** | ★★★★★ 最难（生态/跨端推理） | 外部图形/视觉与音视频算法插件体系 | 严守商用许可红线，接入平台原生/ONNX 外部插件（Alpha Matting 人像抠图、运动跟踪/稳像、OCR、语音降噪、STT/TTS）（P1-6） |

---

## 优先级总览

| 优先级 | 工作项 | 核心目标 | 杠杆与价值 |
| :---: | :--- | :--- | :--- |
| **P0-1** | **跨平台预编译分发与官方 Agent 三件套提审（✅ 核心与质检落地 / ⏳ 待预编译发版与提审）** | 交付 `YACut-cli` 跨平台预编译包（GitHub Releases / Homebrew / Scoop）、`examples/` 复现套件、Agent 端到端评测与各商店上架；配套 `YACut-plugin`（14 平台纯 CLI 零 MCP Skill + AGY MCP App，`check-skills.mjs` 0 错 0 警，`194.9 → 138.63 KiB`）+ `YACut-craft`（6 套模板/审美护栏）+ 引擎防翻车加固（顶层 `--help` 对齐 `41f8010`、中心锚点缩放、OFL 默认字体、`FONT_MISSING_GLYPHS`/`UNKNOWN_FIELD` 强校验） | 本地闭环、CLI/Skill 契约一致性与校验护栏已全部跑通；打通外部用户零编译安装门槛与端到端评测/提审 |
| **P0-2** | **内置运行期 Shader 编译器 + 明文 `.yafx` / `effect check/pack`（✅ 已落地）** | 已静态内嵌 `glslang` + `SPIRV-Cross`（`src/yacut/effect/shader_compiler.{hpp,cpp}`），支持 Full GLSL 450 与 AI Body-Only 双模式自动反射/转译 MSL 2.3、`EffectPackage::compile_inline(...)`、`.yafx` 明文裸目录/ZIP 直读与 `yacut effect check` / `yacut effect pack`（`src/yacut/cli/cmd_effect.cpp`），零外部工具 | 已补齐“本地无现成特效 → AI 现场编写并运行 → 验收固化为 `.yafx`”的终极闭环 |
| **P0-3** | **DecodeSession 审计缺陷修复与分层状态机重构 + `player.cpp` 挂起恢复 Bug** | 按 [decode_session_audit.md](decode_session_audit.md) 与 [decode_session_refactor_design.md](decode_session_refactor_design.md) 重构 `RealClipDecodeSession`（1 主 + 2 子正交状态机、5 桶线程所有权归并、逐帧自描述元数据、消除 UAF/Data Race/同池死锁与 `CB-01~CB-04`），并顺手修复 `player.cpp:361` `suspend(light)->resume->play` 死锁 | 根治解码会话底层并发与生命周期隐患，并为未来多路照片墙/视频墙与审片台高并发打牢底座 |
| **P1-3** | **YACut Review Deck 进阶（画布 `hit_test` 拾取 + 视觉批注快照 + `--watch` / A·B 对比）** | 已落地 WS `get_clip_bounds` 时间轴悬停 OBB 选框、轨道 `guide`/`matte` 标识与蒙版溯源高亮、`GET /api/waveform` 真实音频波形与一级 120fps 导出；剩余：接通引擎 `hit_test` 实现画布点选高亮与 `clip_id` 附着便签；画框/套索批注落盘“带笔迹当帧 PNG 快照（`annotated_image_path`）”回传 VLM；补齐 `--watch` 热重载、A/B 对比、安全区叠层与画布工具预留项（比例/背景/封面）实装 | 让 AI 修改兼具对象级 `clip_id` 精度与零误差多模态看图理解，补齐审片最后一公里 |
| **P1-4** | **`MaskApplyOp` 遮罩、调节层与程序化矢量生成器（✅ 已落地）** | 已完成 `MaskApplyOp`（Alpha / Inv-Alpha / Luma / Inv-Luma 跨轨蒙版）、引导轨 `guide`、调节层 `adjustment`、Lua 5.4 / Skia 2D 矢量 `graphic` 生成器与 `CanvasPass` 多输出端口管线（含 Draft #30 含 `a_bgm` 音轨端到端示例） | 已补齐短视频与动态图形（文字镂空、多输出蒙版、数据图表与矢量 HUD）核心视觉能力 |
| **P1-5** | **高级色彩能力与色度抠像（🟡 Chroma Key / `color_grade` / `clahe` 已落地 / ⏳ 待 RGB 曲线与示波器）** | 已落地 `builtin/chroma_key.yafx`、`builtin/levels.yafx`、统一单 Pass `builtin: "color_grade"`（Metal/Vulkan/CPU 可选 WB + ACEScct Log Levels + 预烘焙 `.cube` Look 3D LUT）、确定性零回读 `builtin: "clahe"`（Metal/Vulkan Compute+Frag + CPU 局部对比度增强/去雾）、`yacut color analyze`（`--keyframes` / `--chroma-key`）与 `yacut color match`（1D L-CDF + 3-Zone 亮度分段 Oklab `.cube`）；剩余 RGB 曲线与 Review Deck 示波器（详见 [advanced_color_grading_design.md](advanced_color_grading_design.md)） | 为 AI 自动成片补齐多机位统一影调、去雾局部对比度、参考图一键仿色与专业绿幕合成能力 |
| **P1-6** | **图形/视觉与音视频算法插件体系（Graphic & AV Algorithms）** | 按 [platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md) 与 [external_plugin_design.md](external_plugin_design.md) 的商用许可红线，通过外部算法插件/平台原生框架接入人像与主体抠图（Alpha Matting）、目标跟踪/稳像配准、OCR 与语音降噪/STT/TTS | 严守核心引擎零 GPL/CC-BY-NC 污染，按需扩展高阶视觉/音频智能剪辑能力 |
| **P1-7** | **`inspect-video` 视觉与动效诊断增强（✅ 已落地）** | 已落地 `--show-bounds` / `--safe-area` / `--crop` 图层锚点叠层、`--onion` 洋葱皮轨迹图、`--detect-scenes` 与 `--contact-sheet auto --by-scene` / 多点 `--at` 拼图 | 已补齐 Agent 无头自检的多图层空间定位、关键帧缓动核验与低 Token 场景/关键点拼图能力 |
| **P1-8** | **Agent CLI 实测摩擦消解（✅ 已落地）** | `audio analyze` 鼓点/BPM/Drop 检测、草稿 `audio at`/`--waveform`、`export --lufs <target\|none>`（含 README `-14 LUFS` 预设对齐）、`draft_validator` `UNKNOWN_EFFECT_ASSET`/`EFFECT_KIND_MISMATCH`/`UNKNOWN_EFFECT_ARG` 强校验、`effect inspect`/`effect list` 与 18 个官方随包 `.yafx` 特效库（`assets/effects/{builtin,filters,transitions,generators}/*.yafx` -> `share/yacut/effects/`，源码独立放 `assets/effects_src/`）均已合入 | 消除 Preset 响度漏归一、未声明特效名静默回退与常规基础转场重复手写摩擦 |
| **P1-9** | **✅ Agent 上下文瘦身（初步，已落地）** | 已完成 `YACut-plugin` Skill 体系结构性拆分与高密度压缩（`194.9 → 138.63 KiB`，`SKILL.md 10.50 KiB`）、`scripts/check-skills.mjs` 自动化质检（`0 error / 0 warning`）、步骤级按需条件加载与 4 级 `video-inspect` 感知漏斗（更深度的接触表 VLM 瓦片压缩与 Subagent 隔离归入 [roadmap.md](roadmap.md) 支柱 ⑩ 持续演进） | 显著降低主 Agent 剪辑上下文占用与多轮漂移风险，为持续演进打下自动化质检基线 |
| **P1-10** | **增量编辑命令与撤销/重做栈（Undo / Redo）** | 落地结构化草稿增量编辑命令 API 与可回溯 Undo/Redo 历史栈（覆盖 L1 参数微调与 L2 轨道/片段变更，兼容 AI 迭代回滚与交互式宿主编辑） | 提升多轮迭代与交互式编辑的安全感与效率，支持一键回退至任意历史版本 |

---

## P0-1：官方 Agent-Native 剪辑配套 Skill（🟡 核心与质检门禁 ✅ / 待预编译发版与提审 ⏳）

### 背景与动机
引擎已具备完整的无头感知（`probe` / `inspect-video` / `extract-audio` / `audio analyze` / `audio at`）、草稿字段级强校验（`validate --json`）、多轨富文本/关键帧/特效/字幕渲染、Preset 交付与 SDK 内嵌 CLI 会话能力；官方三件套 Skill 与审片闭环已落地，当前聚焦发版分发与端到端评测。

### 核心交付
1. **✅ 标准 Skill 目录与入口（已落地）**：已建成 [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin)（`skills/yacut-editor/SKILL.md` + 25 个模块化 `references/`，含 `scripts/check-skills.mjs` 0 错 0 警质检门禁与 `194.9 → 138.63 KiB` 瘦身）与 [`YACut-craft`](https://github.com/chianghuan/YACut-craft)（8 步统一剪辑闭环、6 套行业模板 + Template-Free、量化反 AI 味审美护栏与 Veto Gates），并完成与 `YACut-cli` 顶层 `--help` / Draft v1 / 特效契约的全量对齐。
2. **⏳ Agent 端到端评测基线（待完成）**：
   - 使用仓库现有测试素材设计 2–3 个真实剪辑任务，实测“仅提供自然语言需求 + Skill”的首次 `validate` 通过率与画面/音画达标率，反哺打磨 Skill 表达精度。
3. **🟡 多平台 Agent 插件生态分发与准入合规策略（MIT 插件仓与各平台 Manifest ✅ / 待预编译发版与商店提审 ⏳）**：
   - **许可证严格隔离（硬门槛）**：YACut 引擎本体保持 `AGPL-3.0-or-later OR Commercial` 双许可不变，通过 GitHub Releases 预编译包与 Homebrew/Scoop 分发；对外上架各 Agent 商店时单独维护 **MIT / Apache-2.0 宽松许可的插件壳仓库**（仅含 `SKILL.md`、`references/`、模板与各平台 manifest，不含引擎源码或二进制），满足 Cursor Marketplace（禁用 GPL/AGPL/LGPL）与企业级准入要求，并在 README 中明示引擎双许可边界；
   - **安全审查红线与打包规范**：插件内不夹带未签名二进制，不做 `curl | sh` 安装钩子，严格声明仅访问用户指定素材与输出目录；ZIP 打包必须剔除 macOS `__MACOSX` / `.DS_Store` 元数据；优先采用 **纯 Skill + 调用本地 `yacut` CLI**（无需本地 stdio MCP 白名单审批，覆盖终端型 Agent 最轻量），并准备可复现测试素材与 Prompt 供人工审核；
   - **一仓多 Manifest 分发矩阵**（以 `agentskills.io` 标准 `skills/yacut-editor/SKILL.md` 为共享内核）：
     - **海外自动收录/扫描通道**：**Gemini CLI Extensions Gallery**（根目录 `gemini-extension.json` + GitHub topic `gemini-cli-extension`，24–48h 自动收录）与 **OpenClaw / ClawHub**（`clawhub skill publish`，自动安全扫描上线）；
     - **海外人工审核商店**：**Claude Code 官方目录**（`.claude-plugin/plugin.json` + `claude plugin validate`）、**Cursor Marketplace**（`.cursor-plugin/plugin.json`，强制 MIT/BSD/Apache-2.0）、**OpenAI Plugin Directory**（根目录 `plugin.json` + ZIP 打包 + 组织/身份认证）与 **Antigravity Plugin**（`plugin.json` + `skills/`）；
     - **国内本地 Agent 生态（零改造直接复用）**：
       - **腾讯 WorkBuddy / CodeBuddy**（`open.workbuddy.cn`）：在同仓补充 `.codebuddy-plugin/plugin.json`（唯一命名空间 `name` + 递增语义化 `version`），本地以 `codebuddy --plugin-dir` 验证；上架需完成个人/企业实名认证并通过「安全扫描 + AI 审校 + 人工抽检」三道关卡（支持自主定价商业化，后续也可按需扩展 MCP Apps `ui://` 沙箱审片组件）；
       - **字节 Trae IDE（内置豆包模型）**：直接兼容标准 `SKILL.md`，支持项目级 `.trae/skills/` 与设置页 `.zip` / `SKILL.md` 一键导入及本地 MCP 接入；
     - **纯云端对话生态（⛔ 明确不作为计划）**：豆包 App 云端版 / 网页端、扣子（Coze）商店、Dify 等运行于云端沙箱的平台已明确排除在规划之外；YACut 坚持纯本地优先（Local-First）CLI 架构，不建设云端无头渲染托管后端。

---

## P0-2：✅ 内置运行期 Shader 编译器 + 明文 `.yafx` / `effect check/pack`（已落地）

### 已完成交付
1. **✅ 内置编译模块**（`src/yacut/effect/shader_compiler.{hpp,cpp}`，`third_party/glslang` + `third_party/spirv_cross`）：
   - 静态链接精简版 `glslang` 与 `SPIRV-Cross`，全平台零外部二进制依赖；
   - 支持 **Full GLSL 450** 与 **AI Body-Only** 双模式（自动生成 `std140` UBO、内置 uniform/sampler 槽位与 `SPIRV-Cross` 自动反射/MSL 2.3 转译）；
   - 行号回映结构化诊断与 `spirv_validator` 白名单/词数上限安全护栏。
2. **✅ 接入入口与 CLI**（`src/yacut/effect/effect_package.{hpp,cpp}`、`src/yacut/cli/cmd_effect.cpp`）：
   - 支持纯内存构造 `EffectPackage::compile_inline(...)` 与 `.yafx` 明文裸目录（`package.json` / `manifest.json` + `.frag`/`.lua`）直读，配合 `FsStamp -> reload_from_path() -> SHA-256` 自动热重载；
   - 落地 `yacut effect check <path> --json` 与 `yacut effect pack <src_dir> -o <out.yafx> [--mode precompiled|source] --json`。
3. **✅ 联动更新 P0-1 Skill**：`YACut-plugin` 已拆分独立 `references/glsl-shaders.md` 与 `references/lua-vector.md`，以纯路径明文 `package.json` 裸目录 + `yacut effect check` 作为 Agent 标准特效创作闭环。

---

## P0-3：DecodeSession 审计修复与分层状态机重构（含 `player.cpp` 挂起恢复修复）

### 背景与动机
三轮深度代码审计（[decode_session_audit.md](decode_session_audit.md)）在 `src/yacut/editor/clip_decode_session.{hpp,cpp}`（1,162 行、38 个平铺成员）中定位出 `DS-01`–`DS-09`、`EB-01`–`EB-11` 与 `CB-01`–`CB-04` 等并发竞态、生命周期 UAF、元数据错位（如切软解后仍带 `platform_buffer`）、L1 预热未真实 `configure()` 与同线程池 `sync_wait` 死锁风险；同时 `src/yacut/editor/player.cpp:361` 存在 `suspend(light) -> resume_player -> play` 卡死 Bug。随着多路照片墙/视频墙与时间轴高并发需求临近，需先将解码会话底座收敛为清晰可控的状态机。

### 核心交付（详见 [decode_session_refactor_design.md](decode_session_refactor_design.md)）
1. **“1 主 + 2 子”正交分层状态机**：显式收口 `LifecycleState`（`Cold → OpeningL0 → ReadyL0_Video → ConfiguringL1 → ReadyL1_Video → Closing → Closed` / `Ready_Lottie`）、`DecoderTier`（硬解 / 重建自愈 / 软解）与 `EpochPlan`（缓存命中 / 顺序续解 / 物理 seek），消灭非法笛卡尔积状态并落实真实 L1 后台 `configure()`（根治 `CB-03`）。
2. **按线程所有权的 5 桶内存归并 + 逐帧自描述元数据**：消除 `lifecycle_mutex_` 半覆盖造成的 UAF/Data Race（`DS-01`/`DS-02`/`EB-02`），`DynamicDecodedPacket` 直接从单帧 `hal::DecodedFrame` 透传动态格式与 `TextureKind`，根治软硬解切换类型混淆（`EB-01`/`CB-01`）。
3. **纯函数优化策略层 + 同池零阻塞关闭**：解耦 `ScrubPlanner` / `probe_cache_` 副作用（`CB-02`），严禁同池 `sync_wait`；同步修复 `player.cpp:361` 的 `abort_in_flight(/*permanent=*/!preserve_shared_pipeline)` 并补齐 `suspend(light) -> resume_player -> play`（含真实音轨）与多会话高并发回归单测。

---

## P1-3：YACut Review Deck 进阶（🟡 时间轴悬停 OBB / 蒙版徽标 / 音频波形 ✅；待补画布 `hit_test` / 视觉批注快照 / `--watch` / A·B 对比 ⏳）

### 已完成 ✅
- **多轨缩略图与真实音频波形时间轴**：`ThumbnailService` + `MediaGrabber` L1/L2 缓存、`GET /api/waveform` 音频峰值包络缓存与前端 Retina 波形渲染、可调高度、10ms 刻度缩放、统一 2D 滚动与播放头边缘自动跟随、点击片段/特效/转场批注；
- **WS `get_clip_bounds` 时间轴悬停 OBB 选框**（`preview_session_commands.cpp`）：悬停时间轴片段实时在舞台叠加旋转 OBB 选框、角标与锚点；
- **轨道 `guide` / `matte` 徽标与蒙版溯源高亮**（`thumbnail_service.cpp`）：时间轴展示 `GUIDE` 徽标、`◐` 蒙版气泡、右侧单行悬浮详情与源轨道/源特效跨轨高亮；
- **15 语种 i18n、实时预览画质/帧率切换与一级 120fps 离线导出弹窗**（含 ProRes 默认 SRT 旁挂与字幕旁挂选项）。

### 剩余待做 ⏳
- **`--watch <draft.json>` 毫秒级热重载**（`apps/preview_common/` + `apps/macos_preview/` + `apps/windows_preview/`）：文件变更防抖监听、L1 参数变更零停播热刷、L2/L3 变更保持当前播放头自动重刷首帧、校验失败时在 HUD 保留旧画面并展示结构化错误；
- **逐帧步进与画布 `hit_test` 对象拾取**：点击或框选画布触发 `hit_test()` / `query_clip_bounds()` 高亮目标图层外框，自动将批注绑定至精确 `clip_id + track_id + 时间码 + 归一化包围盒`（桌面端同步支持一键复制结构化剪贴板片段）；
- **视觉批注光栅化快照回传（受 `fframes` Review UI 启发）**：当用户在 Review Deck 画框、手绘闭合套索或打点提交修改意见时，除结构化 JSON 坐标与命中 `clip_id` 外，自动将“当前视频帧 + 用户标注笔迹”光栅化合成为本地临时 PNG，并在 `yacut preview notes --json` / MCP `get_review_notes` 中附带 `annotated_image_path`，供多模态 Agent 直接读图实现零歧义空间理解；
- **A/B 对比、安全区叠层与画布工具实装**：支持修改前后同帧 A/B 快速比对、平台安全区参考线叠层，并将 Review Deck 底部已预留的画布工具槽位（画幅比例 / 背景 / 封面）接入真实后端能力。

---

## P1-4：✅ `MaskApplyOp` 遮罩、调节层与程序化矢量生成器（已落地）

### 已完成交付
- **✅ `MaskApplyOp` 跨轨蒙版、引导轨与调节层**：Metal / Vulkan / CPU 一致实现 `alpha` / `inv_alpha` / `luma` / `inv_luma` 遮罩混合、隐藏 `guide: true` 蒙版源轨、`adjustment: true` 调节层与跨轨/多输出端口 `tracks[].matte`（含循环依赖检测 `MATTE_DEPENDENCY_CYCLE`）；
- **✅ Lua 5.4 / Skia 2D 矢量 `graphic` 生成器与 `CanvasPass` 多输出端口管线**：支持 `type: "graphic"`、`vector_style` SVG trim-path/样式覆盖、`json` 结构化参数与 `outputs[]`/`exports{}` 多端口输出（含 Draft #30 含 `a_bgm` 音轨端到端示例与全套单测）。

---

## P1-5：高级色彩能力与色度抠像（🟡 `builtin: "color_grade"`、`builtin: "clahe"` 与 Chroma Key 已落地 / ⏳ 待 RGB 曲线与示波器）

### 已完成交付 ✅
1. **统一单 Pass `builtin: "color_grade"`（Metal / Vulkan / CPU）**：在单 Pass 中融合可选线性白平衡（`wb_gain`）、ACEScct Log Levels（`in_black`/`in_white`/`gamma`/`out_black`/`out_white`）与预烘焙 `.cube` Look 3D LUT（`lut_space`/`lut_intensity`/`intensity`），支持片段/轨道/调节层挂载、零开销身份短接与 L1 关键帧；
2. **确定性零回读 `builtin: "clahe"`（Metal / Vulkan Compute+Frag + CPU）**：ACEScct Log 128-bin 分块直方图 + `global_blend` 全局直方图混合防呼吸闪烁 + `clip_limit` 截断重分配 + 双线性 CDF 保色相亮度增益，支持 `strength <= 0` 零开销短接与全参数 L1 关键帧；
3. **色度抠像与测色 CLI**：已落地 `builtin/chroma_key.yafx`、`builtin/levels.yafx`、`yacut color analyze`（Log/ACEScct 自动曝光白平衡、2-Pass 切镜防闪烁 `--keyframes`、绿/蓝幕吸色 `--chroma-key`）与 `yacut color match`（Oklab 统计迁移导出 `.cube` Look LUT）。

### 剩余待做 ⏳
- **RGB 曲线（Tone / RGB Curves）** 与 **Review Deck 色彩示波器（Scopes）**（详见 [advanced_color_grading_design.md](advanced_color_grading_design.md)）。

---

## P1-6：图形/视觉与音视频算法插件体系（Graphic & AV Algorithms）

### 背景与动机
人像抠图、目标跟踪/稳像、OCR、语音降噪与 STT/TTS 等高阶算法涉及大模型权重与平台专有 NPU 框架，需要同时兼顾跨平台一致性、安装包体积与严格商用许可合规（详见 [platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md) 与 [external_plugin_design.md](external_plugin_design.md)）。

### 核心交付
1. **统一外部算法插件边界与许可合规门禁**：严守代码与模型权重“双许可”绿灯基线（零 GPL / CC-BY-NC 污染核心引擎）；
2. **视觉/图形算法优先接入**：优先对接平台原生免费框架（Apple Vision / WinML-DirectML / Android ML Kit-LiteRT）及可商用跨平台推理后端（ONNX Runtime / OpenCV），逐步落地主体/人像抠图、目标跟踪与稳像配准、画面 OCR 识别；
3. **音频智能算法协同**：对接语音降噪/人声分离、词级时间戳 STT（驱动自动字幕与文稿粗剪）与 TTS 配音插件钩子。

---

## P1-7：✅ `inspect-video` 视觉与动效诊断增强（已落地）

### 已完成交付（`src/yacut/cli/cmd_inspect_video.cpp`、`inspect_visual_helpers.cpp`）
1. **✅ 按需视觉叠层与局部放大**：已落地 `--show-bounds`（OBB 外框 + `clip_id` 角标）、`--safe-area [auto|vertical-9x16|reels-ads|title-safe|T,R,B,L]` 与 `--crop <x,y,w,h>`；
2. **✅ 图像锚点 + JSON 数值双通道输出**：`--show-bounds --json` 同步输出 `bounds[]` 与 `safe_area` 结构化坐标；
3. **✅ 洋葱皮运动轨迹合成图**：已落地 `--onion <start_ms:end_ms:count>`；
4. **✅ 场景切分与指定时刻/区间拼图**：已落地 `--detect-scenes`（`scenes[]` / `static_ranges[]` / `black_frames[]`）、`--contact-sheet auto --by-scene`（`--max-cells`），并解除 `--contact-sheet` 与 `--at <t1,t2,...>` / `--range` 的互斥。

---

## P1-8：✅ Agent CLI 实测摩擦消解（已落地）

### 已完成交付
1. **✅ `yacut audio analyze --beats` 音乐节拍与能量突变检测（已落地）**（`src/yacut/core/dsp/beat_detector.cpp`、`media_audio_analyze.cpp`）：已实现纯 C++ Spectral Flux Onset + BPM / Beat Grid 与 Drop 检测，输出 `beats_analyzed`、`estimated_bpm`、`bpm_confidence`、`beat_timestamps_ms[]` 与 `energy_drops_ms[]`。
2. **✅ `yacut export --lufs <target|none>` 显式响度覆盖与文档示例对齐（已落地）**（`src/yacut/cli/cmd_draft.cpp`、`cmd_info.cpp`、`README.md`、`README.en.md`）：已支持 `--lufs <dB|none>` 覆盖 Preset 默认响度目标，并将 README 快速上手示例对齐为含 `-14 LUFS` 的 `youtube_1080p_sdr`。
3. **✅ `draft_validator` 与 CLI 特效强校验（已落地）**（`src/yacut/draft/draft_validator*.{hpp,cpp}`、`src/yacut/cli/cmd_draft.cpp`）：覆盖 `UNKNOWN_EFFECT_ASSET`、`EFFECT_KIND_MISMATCH`（转场/滤镜/生成器错位绑定）与 `UNKNOWN_EFFECT_ARG`（未声明参数名及合法参数提示）。
4. **✅ 官方随包外部 `.yafx` 通用特效库与 `effect inspect`/`list`（已落地）**（`assets/effects/{builtin,filters,transitions,generators}/*.yafx`、`assets/effects_src/`、`CMakeLists.txt`、`src/yacut/effect/effect_manifest.{hpp,cpp}`、`src/yacut/cli/cmd_effect.cpp`）：18 个官方 `.yafx` 包（2 基础能力 `builtin/` + 6 滤镜 `filters/` + 7 转场 `transitions/` + 3 Lua/Skia 生成器 `generators/`）随 `share/yacut/effects/` 保留目录结构安装分发，提供无编译快速 `effect inspect`/`effect list` 发现接口，全量 18/18 通过 `yacut effect check` 校验。

---

## P1-9：✅ Agent 上下文瘦身（初步，已落地）

### 已完成交付（2026-12-31）
1. **✅ Skill 体积大幅瘦身与结构拆分**：`YACut-plugin` + `YACut-craft` 总 Skill 体积由 `194.9 KiB` 压缩至 **`138.63 KiB`**（`SKILL.md` `13.83 → 10.50 KiB`），拆分独立 `glsl-shaders.md` / `lua-vector.md` / `presets.md` 并实现步骤级条件按需加载；
2. **✅ 自动化质检与 4 级感知漏斗**：落地 `scripts/check-skills.mjs`（`0 error / 0 warning`，25/25 引用可达、9/9 `references/craft/` 字节级同步）与 Text/ASR/Scene-First 4 级 `video-inspect` 漏斗。

> 后续更深度的多模态接触表 VLM 瓦片压缩预算、单次读图笔记复用与重型素材 Subagent 隔离，已归入 [roadmap.md](roadmap.md) 第 5 节支柱 ⑩（**Agent 上下文演进和防劣**）持续演进。

---

## P1-10：增量编辑命令与撤销/重做栈（Undo / Redo）

### 核心交付
1. **结构化增量编辑命令 API**：提供面向 L1 参数微调与 L2 轨道/片段变更的确定性增量命令接口，避免整份草稿盲目覆盖；
2. **可回溯 Undo / Redo 历史栈**：支持按操作粒度一键撤销/重做与历史快照恢复，同时服务交互式宿主（Review Deck / 移动端 App）与 AI Agent 多轮安全回滚。

---

## P2 后续备选池（按需排期 / 远期低优）

以下能力已有清晰边界，在完成上述 P0/P1 主线后按产品诉求择机推进：
- **剪辑风格反向萃取沉淀（Style Extraction Meta-Skill，受小红书 `FireRed-OpenStoryline` `create_profile_style_skill` 启发）**：当用户在 Review Deck 经多轮批注把一条成片调校满意后，支持 Agent 从当前草稿拓扑、参数分布与修改历史中反向提炼出用户的节奏偏好、叙事结构、字幕/花字克制度与混音习惯，一键生成并沉淀为本地可复用的专属风格模板 `SKILL.md`；
- **外挂 `subtitle` 轨局部字词样式与局部 `.yafx` 特效支持**：在保留外挂 `.srt` / `.vtt` / `.asr.json` 字幕轨轻量挂载（`params.tracks.<id>.text_style` 全局样式）的同时，支持按句（Cue ID / 时间区间）或关键词规则在外挂字幕轨上声明局部 `spans[]` 高亮及局部 `[start, end)` `.yafx` GPU 特效覆盖，无需将整条字幕轨展开为数百个视频轨 `type: "text"` 片段；
- **✅ 程序化 2D 矢量与 `spring()` 动效（已落地）**：`EffectKind::generator` / `type: "graphic"` + Lua 5.4 4-module DSL（含 `anim.spring`）+ Skia 矢量后端与 `CanvasPass` 多输出端口已合入 `master`；
- **音频进阶与无听觉 Agent 混音诊断 CLI**：
  - **✅ 面向无听觉 Agent 的混音自检（已落地）**（`src/yacut/cli/cmd_audio.cpp`、`draft_audio_analyze.cpp`、`audio_waveform_render.cpp`）：已落地 `yacut audio at <draft.json> --at <ms[,ms...]> --json`（输出活跃音轨、源偏移、有效增益、`track_rms_db`/`mix_rms_db`/`clipping_risk`/`silent_gap`）与 `yacut audio analyze <draft.json> --waveform <out.png> --json`（叠合波形、短时 LUFS、切点竖线与 `unexpected_silent_ranges`）；
  - **⏳ 底层能力（待完成）**：Audio Ducking 自动闪避（含 `< 0.8 s` 短气口迟滞防抽吸）、混音热路径 SIMD/`vDSP` 向量化、WAV >4 GB RF64 支持、STT/TTS 外部插件桥接；
- **移动端进阶**：Android `AHardwareBuffer` 外部纹理零拷贝与 `AImageDecoder`、移动端硬件 sRGB 线性工作纹理与无 OCIO 精简内置 Log/ODT；
- **高阶 NLE 工程与物理机回归**：复合片段草稿入口、代理媒体（Proxy Media）、物理 Linux GPU/VA-API/ALSA 实机回归；
- **全景/球面素材支持（远期低优）**：360° Equirectangular → 平面 Reframe 虚拟运镜节点与球面元数据 `sv3d`/`st3d` 透传。

---

## 待修引擎 Bug（Known Bugs）

- ✅ **`suspend(SuspendLevel::light)` → `resume_player()` → `play()` 卡死已修复**：[`src/yacut/editor/player.cpp:361`](../src/yacut/editor/player.cpp#L361) 已改为 `abort_in_flight(/*permanent=*/!preserve_shared_pipeline)`，并在 `tests/unit/lifecycle_recovery_test.cpp` 补齐含真实音轨的 `SuspendLightThenResumeAndPlayDoesNotDeadlock` 回归单测（覆盖 `resume_player` 复用 `last_audio_output_`、播放态轻挂起自动续播及 `attach_surface` 直连起播 3 条路径）。
