# YACut.CLI 下一阶段工作重点（Next Priorities）

> **基线日期**：2026-12-31（基于 `master` 最新基线 `41f8010`，已完成六端原生代码底座含鸿蒙 OHOS、色彩科学、文字字幕 Phase 1A/1B、`.yafx` 多 Pass GPU 特效、**`MaskApplyOp` 跨轨蒙版/引导轨/调节层 + Lua/Skia `graphic` 程序化矢量生成器与多输出端口管线**、**`inspect-video` 视觉叠层/安全区/洋葱皮/场景切分 + `audio analyze` BPM/鼓点/Drop 检测与草稿级波形诊断**、生命周期恢复 Phase 1–4、断点无损续导、SDK 内嵌 CLI 解释器（含 `cmd_info.cpp` 顶层 `yacut --help` 全量对齐）、**YACut Review Deck（多轨缩略图时间轴 / WS `get_clip_bounds` 悬停 OBB 选框 / 轨道 `guide`·`matte` 元数据 / `GET /api/waveform` 真实音频波形 / 15 语种 i18n / 实时预览画质切换 / 后台离线导出弹窗含 120fps）+ `yacut preview` 纯 CLI 审片闭环**，以及三件套生态 `YACut-cli` / `YACut-plugin`（`scripts/check-skills.mjs` 0 错 0 警，总 Skill 体积从 `194.9 KiB` 压缩至 `138.63 KiB`） / `YACut-craft`）
> **定位**：随着引擎底层、全端底座、内置运行期 Shader 编译器（`glslang + SPIRV-Cross` + `yacut effect check/pack`）与三件套 Agent 审片闭环全面成型，下一阶段的核心目标聚焦于 **“打通外部用户一键安装分发（Prebuilt Releases） + 根治 `DecodeSession` 并发/生命周期缺陷（P0-3） + Review Deck 画布 `hit_test` 精准拾取与高阶视觉/色彩能力”**。
> **关联文档**：[roadmap.md](roadmap.md)、[decode_session_audit.md](decode_session_audit.md)、[decode_session_refactor_design.md](decode_session_refactor_design.md)、[advanced_color_grading_design.md](advanced_color_grading_design.md)、[platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md)、[external_plugin_design.md](external_plugin_design.md)、[draft_v1_schema_guide.md](draft_v1_schema_guide.md)、[effect_package_design.md](effect_package_design.md)、[preview_reviewer_requirements.md](preview_reviewer_requirements.md)、[motion_graphics_and_remotion_research.md](motion_graphics_and_remotion_research.md)

---

## 优先级总览

| 优先级 | 工作项 | 核心目标 | 杠杆与价值 |
| :---: | :--- | :--- | :--- |
| **P0-1** | **官方 Agent 三件套与审片闭环（✅ 核心与一致性对齐落地 / 🟡 待预编译发版）** | `YACut-plugin`（14 平台纯 CLI 零 MCP Skill + AGY MCP App，已落地 `check-skills.mjs` 质检门禁 `0 error / 0 warning` 与 `194.9 → 138.63 KiB` 瘦身）+ `YACut-craft`（剪前六步导演 SOP/审美护栏/6 套弹性模板/分层配对强警告）+ 引擎侧防翻车加固（顶层 `yacut --help` 全量对齐 `41f8010`、中心锚点缩放、随包 SIL OFL 中英默认兜底字体 `Inter` + `Noto Sans SC` 与全语种 OS 原生系统字体回落、`FONT_MISSING_GLYPHS` 真缺字拦截、`UNKNOWN_FIELD` 错位字段强校验） | 本地闭环、CLI/Skill 契约一致性与校验护栏已全部跑通；**下一步关键前置是发布 `YACut-cli` 跨平台预编译包（GitHub Releases / Homebrew / Scoop）** 与端到端评测/提审 |
| **P0-2** | **内置运行期 Shader 编译器 + 明文 `.yafx` / `effect check/pack`（✅ 已落地）** | 已静态内嵌 `glslang` + `SPIRV-Cross`（`src/yacut/effect/shader_compiler.{hpp,cpp}`），支持 Full GLSL 450 与 AI Body-Only 双模式自动反射/转译 MSL 2.3、`EffectPackage::compile_inline(...)`、`.yafx` 明文裸目录/ZIP 直读与 `yacut effect check` / `yacut effect pack`（`src/yacut/cli/cmd_effect.cpp`），零外部工具 | 已补齐“本地无现成特效 → AI 现场编写并运行 → 验收固化为 `.yafx`”的终极闭环 |
| **P0-3** | **DecodeSession 审计缺陷修复与分层状态机重构 + `player.cpp` 挂起恢复 Bug** | 按 [decode_session_audit.md](decode_session_audit.md) 与 [decode_session_refactor_design.md](decode_session_refactor_design.md) 重构 `RealClipDecodeSession`（1 主 + 2 子正交状态机、5 桶线程所有权归并、逐帧自描述元数据、消除 UAF/Data Race/同池死锁与 `CB-01~CB-04`），并顺手修复 `player.cpp:361` `suspend(light)->resume->play` 死锁 | 根治解码会话底层并发与生命周期隐患，并为未来多路照片墙/视频墙与审片台高并发打牢底座 |
| **P1-3** | **YACut Review Deck 进阶（画布 `hit_test` 拾取 + 视觉批注快照 + `--watch` / A·B 对比）** | 已落地 WS `get_clip_bounds` 时间轴悬停 OBB 选框、轨道 `guide`/`matte` 标识与蒙版溯源高亮、`GET /api/waveform` 真实音频波形与一级 120fps 导出；剩余：接通引擎 `hit_test` 实现画布点选高亮与 `clip_id` 附着便签；画框/套索批注落盘“带笔迹当帧 PNG 快照（`annotated_image_path`）”回传 VLM；补齐 `--watch` 热重载、A/B 对比、安全区叠层与画布工具预留项（比例/背景/封面）实装 | 让 AI 修改兼具对象级 `clip_id` 精度与零误差多模态看图理解，补齐审片最后一公里 |
| **P1-4** | **`MaskApplyOp` 遮罩、调节层与程序化矢量生成器（✅ 已落地）** | 已完成 `MaskApplyOp`（Alpha / Inv-Alpha / Luma / Inv-Luma 跨轨蒙版）、引导轨 `guide`、调节层 `adjustment`、Lua 5.4 / Skia 2D 矢量 `graphic` 生成器与 `CanvasPass` 多输出端口管线（含 Draft #30 含 `a_bgm` 音轨端到端示例） | 已补齐短视频与动态图形（文字镂空、多输出蒙版、数据图表与矢量 HUD）核心视觉能力 |
| **P1-5** | **高级色彩能力与色度抠像（Color Grading & Chroma Key）** | 落地 Log/Oklab 空间高阶直方图调色（色阶/曲线、镜头间 Shot Match、自动曝光/白平衡、CLAHE 去雾、防闪烁 2-Pass/LUT 策略）与绿/蓝幕 Chroma Key（含 Despill 与羽化，详见 [advanced_color_grading_design.md](advanced_color_grading_design.md)） | 为 AI 自动成片补齐多机位统一影调、参考图一键仿色与专业绿幕合成能力 |
| **P1-6** | **图形/视觉与音视频算法插件体系（Graphic & AV Algorithms）** | 按 [platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md) 与 [external_plugin_design.md](external_plugin_design.md) 的商用许可红线，通过外部算法插件/平台原生框架接入人像与主体抠图（Alpha Matting）、目标跟踪/稳像配准、OCR 与语音降噪/STT/TTS | 严守核心引擎零 GPL/CC-BY-NC 污染，按需扩展高阶视觉/音频智能剪辑能力 |
| **P1-7** | **`inspect-video` 视觉与动效诊断增强（✅ 已落地）** | 已落地 `--show-bounds` / `--safe-area` / `--crop` 图层锚点叠层、`--onion` 洋葱皮轨迹图、`--detect-scenes` 与 `--contact-sheet auto --by-scene` / 多点 `--at` 拼图 | 已补齐 Agent 无头自检的多图层空间定位、关键帧缓动核验与低 Token 场景/关键点拼图能力 |
| **P1-8** | **Agent CLI 实测摩擦消解（🟡 BPM/鼓点与波形诊断已落地；待补 `export --lufs` 与随包 `.yafx` 强校验）** | `audio analyze` 鼓点/BPM/Drop 检测与草稿 `audio at` / `--waveform` 诊断图已合入；剩余：`export` 新增 `--lufs <target\|none>` 覆盖参数并对齐 README 示例、扩充随预编译包分发的外部通用 `.yafx` 包并将未注册特效包收紧为 `validate` 报错 | 消除 Preset 响度漏归一及 `P0-2` 落地前外部预置转场包不足/隐性回退硬切的实测摩擦 |
| **P1-9** | **Agent 多模态上下文瘦身（素材接触表与审片上下文治理）** | 优化 `inspect-video --contact-sheet` 默认单格分辨率 / JPEG 压缩率与 VLM Token 占用；支持精简文本/JSON 场景摘要与“单次看图 + 时间码文字笔记复用”（迭代改稿仅复检受影响时间戳）；规范化重型素材分诊（接触表 + 原始 ASR）的子 Agent 上下文隔离 | 避免长视频/多素材审片时高分辨率图片与冗长转写撑爆主 Agent 上下文窗口，显著降低多轮剪辑 Token 成本 |

---

## P0-1：官方 Agent-Native 剪辑配套 Skill

### 背景与动机
引擎已具备完整的无头感知（`probe` / `inspect-video` / `extract-audio` / `audio analyze`）、草稿字段级强校验（`validate --json`）、多轨富文本/关键帧/特效/字幕渲染、Preset 交付与 SDK 内嵌 CLI 会话能力，但尚未提供面向大模型的官方 Skill。裸用模型写 Draft JSON 容易出现跳过素材探测、混淆 L2 `clip.effects[]` 与 L1 `text_style.spans[]`、混用时间坐标系、忽略转场 `handle` 余量、缺少视觉自检等典型失误。

### 核心交付
1. **标准 Skill 目录与入口**（如 `skills/yacut-editor/SKILL.md` + `references/`，遵循跨 Agent 通用的 Markdown Skill 规范，适配 Antigravity / Claude Code / Cursor / Codex 等）：
   - **6 步标准剪辑闭环**：
     1. 环境与预设发现（`yacut doctor --json`、`yacut presets --json`）；
     2. 素材多模态感知（`probe` 旋转/帧率/HDR + `audio analyze` 静音/响度/峰值 + `inspect-video --contact-sheet` 看画面）；
     3. 声明式编排与增量热改（构造 `draft.json` 或局部 L1 Patch）；
     4. 离线强校验与自修（`yacut validate --json` 按 JSON Pointer 精准修错）；
     5. 视觉与听觉验收（`inspect-video --contact-sheet` 检查关键帧/花字/字幕/转场构图与裁切）；
     6. 合规交付导出（`yacut export --json`，按目标平台选 Preset 与 `-14/-16 LUFS` 响度归一）。
   - **高频剪辑 Recipe 库**：口播去气口粗剪、节奏/音乐踩点混剪、富文本花字 + 局部 `.yafx` 动效 + SRT/卡拉 OK 字幕、多机位 Log IDT 调色、9:16 竖屏短视频成片。
   - **Draft v1 速查与常见踩坑避雷清单**：相对 POSIX 路径规则、时间坐标对照（时间线 ms / 片段局部 ms / 特效参数归一化 `[0, 1]`）、L1/L2/L3 边界、转场 `handle`/`ripple` 规则、已内置 `.yafx` 特效清单。
2. **Agent 端到端评测基线**：
   - 使用仓库现有测试素材设计 2–3 个真实剪辑任务，实测“仅提供自然语言需求 + Skill”的首次 `validate` 通过率与画面/音画达标率，反哺打磨 Skill 表达精度。
3. **多平台 Agent 插件生态分发与准入合规策略**：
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

## P0-2：内置运行期 Shader 编译器 + `inline_effect`（零外部工具）

### 背景与动机
当前 `.yafx` 依赖外部 `tools/pack_yafx.py` 与宿主机 `glslangValidator` / `spirv-cross` 离线打包，AI Agent 在纯 CLI 或移动端 SDK 内嵌 CLI 会话中无法“发现本地特效库缺某个效果 → 实时写一段 Shader 直接跑出画面”。

### 核心架构（100% 复用既有 `EffectPackage` 与 `EffectOp`）

```text
AI 生成 GLSL 450 字符串（支持极简 body-only 模板自动拼接 std140 UBO 头）
  ──▶ 内置静态链接 glslang（Apache-2.0/BSD，零外部依赖）──▶ SPIR-V 1.3
        ├──▶ 现有 spirv_validator 白名单 + 最大指令/循环护栏（防 GPU TDR）
        └──▶ 内置静态链接 SPIRV-Cross（Apache-2.0）──▶ Metal MSL（走现有 newLibraryWithSource）
  ──▶ 生成标准不可变 EffectPackage（按源码 + 参数 SHA-256 去重缓存）
  ──▶ 无缝接入现有 EffectOp / TransitionOp / Text 局部特效 / 离线导出与断点续导
```

### 核心交付
1. **内置编译模块**（`src/yacut/effect/shader_compiler.{hpp,cpp}`）：
   - 静态链接 `glslang` 与 `SPIRV-Cross`，全平台（macOS / Windows / Linux / iOS / Android）零外部二进制依赖；
   - 支持 **Body-only 简写模板**（AI 仅声明参数列表并编写 `vec4 effect_main(vec2 uv)`，引擎自动生成严格 `std140` 对齐的 UBO、内置 `u_time`/`u_progress`/`u_resolution`/`u_input` 与绑定槽位，消除对齐与槽位错配）；同时兼容完整 GLSL 450；
   - **行号映射的结构化诊断**：编译报错时将行号映射回 AI 源码行，通过 `validate --json` / SDK 返回，支持 Agent 1 轮自动修错；
   - **安全护栏**：复用 `spirv_validator.cpp` 白名单，补充最大指令数/禁用危险扩展约束，防止 AI 生成死循环触发 GPU TDR / 看门狗重置。
2. **三端一致接入入口**：
   - **草稿内联**：Draft `assets` 新增 `"kind": "inline_effect"`（携带 `code`、`params` 与可选多 Pass），单份 JSON 直接运行、预览、导出，无需落盘中间 `.yafx`；
   - **SDK 热注册 API**：`YACutEditor::register_inline_effect(id, InlineEffectSpec)`，支持会话内实时改代码热重载；
   - **CLI 特效子命令**：`yacut effect check`（快速编译校验 + JSON 报错）与 `yacut effect pack`（零外部工具将满意的内联特效固化打包为标准 `.yafx` 沉淀进本地特效库）。
3. **联动更新 P0-1 Skill**：将“本地无特效 → 编写 `inline_effect` → 视觉验收 → `effect pack` 入库”写入 Skill，形成完整创作飞轮。

---

## P0-3：DecodeSession 审计修复与分层状态机重构（含 `player.cpp` 挂起恢复修复）

### 背景与动机
三轮深度代码审计（[decode_session_audit.md](decode_session_audit.md)）在 `src/yacut/editor/clip_decode_session.{hpp,cpp}`（1,162 行、38 个平铺成员）中定位出 `DS-01`–`DS-09`、`EB-01`–`EB-11` 与 `CB-01`–`CB-04` 等并发竞态、生命周期 UAF、元数据错位（如切软解后仍带 `platform_buffer`）、L1 预热未真实 `configure()` 与同线程池 `sync_wait` 死锁风险；同时 `src/yacut/editor/player.cpp:361` 存在 `suspend(light) -> resume_player -> play` 卡死 Bug。随着多路照片墙/视频墙与时间轴高并发需求临近，需先将解码会话底座收敛为清晰可控的状态机。

### 核心交付（详见 [decode_session_refactor_design.md](decode_session_refactor_design.md)）
1. **“1 主 + 2 子”正交分层状态机**：显式收口 `LifecycleState`（`Cold → OpeningL0 → ReadyL0_Video → ConfiguringL1 → ReadyL1_Video → Closing → Closed` / `Ready_Lottie`）、`DecoderTier`（硬解 / 重建自愈 / 软解）与 `EpochPlan`（缓存命中 / 顺序续解 / 物理 seek），消灭非法笛卡尔积状态并落实真实 L1 后台 `configure()`（根治 `CB-03`）。
2. **按线程所有权的 5 桶内存归并 + 逐帧自描述元数据**：消除 `lifecycle_mutex_` 半覆盖造成的 UAF/Data Race（`DS-01`/`DS-02`/`EB-02`），`DynamicDecodedPacket` 直接从单帧 `hal::DecodedFrame` 透传动态格式与 `TextureKind`，根治软硬解切换类型混淆（`EB-01`/`CB-01`）。
3. **纯函数优化策略层 + 同池零阻塞关闭**：解耦 `ScrubPlanner` / `probe_cache_` 副作用（`CB-02`），严禁同池 `sync_wait`；同步修复 `player.cpp:361` 的 `abort_in_flight(/*permanent=*/!preserve_shared_pipeline)` 并补齐 `suspend(light) -> resume_player -> play`（含真实音轨）与多会话高并发回归单测。

---

## P1-3：YACut Review Deck 进阶（`--watch` 热重载 + `hit_test` 拾取 + 视觉批注快照 + A/B 对比）

### 背景与动机
需求已在 [preview_reviewer_requirements.md](preview_reviewer_requirements.md) 定稿；Review Deck Web 审片台已落地多轨缩略图时间轴（`ThumbnailService` + `MediaGrabber` L1 内存 LRU / L2 磁盘缓存、可调高度、10ms 刻度缩放、点击片段/特效/转场批注）、画布点选/框选/套索标注、15 语种 i18n（含区域平台预设与 RTL）、实时预览分辨率/帧率切换、离线导出弹窗（含 ProRes 默认 SRT 旁挂与字幕旁挂选项）及音量控制；底层 `YACutEditor::load()` L1/L2/L3 降级热更、`update_params()` 和线程安全 `hit_test()` / `query_clip_bounds()` 也均已实现，剩余高阶审片交互最后一公里增强。

### 核心交付
- **`--watch <draft.json>` 毫秒级热重载**（`apps/preview_common/` + `apps/macos_preview/` + `apps/windows_preview/`）：文件变更防抖监听、L1 参数变更零停播热刷、L2/L3 变更保持当前播放头自动重刷首帧、校验失败时在 HUD 保留旧画面并展示结构化错误；
- **逐帧步进与画布 `hit_test` 对象拾取**：点击或框选画布触发 `hit_test()` / `query_clip_bounds()` 高亮目标图层外框，自动将批注绑定至精确 `clip_id + track_id + 时间码 + 归一化包围盒`（桌面端同步支持一键复制结构化剪贴板片段）；
- **视觉批注光栅化快照回传（受 `fframes` Review UI 启发）**：当用户在 Review Deck 画框、手绘闭合套索或打点提交修改意见时，除结构化 JSON 坐标与命中 `clip_id` 外，自动将“当前视频帧 + 用户标注笔迹”光栅化合成为本地临时 PNG，并在 `yacut preview notes --json` / MCP `get_review_notes` 中附带 `annotated_image_path`，供多模态 Agent 直接读图实现零歧义空间理解；
- **A/B 对比、安全区叠层与画布工具实装**：支持修改前后同帧 A/B 快速比对、平台安全区参考线叠层，并将 Review Deck 底部已预留的画布工具槽位（画幅比例 / 背景 / 封面）接入真实后端能力。

---

## P1-4：`MaskApplyOp` 遮罩与调节层

### 背景与动机
[src/yacut/editor/ops/effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp) 中的 `eval_mask_apply()` 当前仍为直通占位；补齐后即可打通“大字镂空透出视频”、“圆角/几何形状裁剪视频”、“跨轨 Track Matte 蒙版”与“调节层全局/局部调色”，也是 [motion_graphics_and_remotion_research.md](motion_graphics_and_remotion_research.md) 中向程序化动效演进的必经一环。

### 核心交付
- 落地 `MaskApplyOp`（Metal / Vulkan / CPU 一致实现 Alpha / Inverted Alpha / Luma 遮罩混合与羽化）；
- 开放草稿层 `mask` / `matte_source_track` 与 `adjustment` 调节层入口，并纳入 `draft.v1.schema.json`、`draft_validator` 与单元/端到端单测。

---

## P1-5：高级色彩能力与色度抠像（Color Grading & Chroma Key）

### 背景与动机
当前引擎已具备线性 `RGBA16F` + `ACES 2.0 / OCIO v2` + `.cube` 3D LUT 基础色彩管线，但尚未补齐面向 AI 自动化调色与多机位混剪的高阶统计调色与色度抠像能力（详见 [advanced_color_grading_design.md](advanced_color_grading_design.md)）。

### 核心交付
1. **感知/对数空间高阶直方图调色**（严禁在线性光下直接均匀分箱，统一经 Log2 / ACEScct / Oklab Shaper 映射）：
   - **色阶与色调曲线（Levels & Tone Curves）**、**自动曝光与自动白平衡（分位数裁剪）**、**镜头间色彩匹配（Shot Match / Oklab 统计迁移与 3D LUT 拟合）**、**局部对比度增强（CLAHE / 去雾）**；
   - **视频防闪烁策略**：默认支持片段级静态 LUT 拟合与关键帧插值（保证随机 Seek 确定性），并规划 2-Pass 切镜点平滑分析。
2. **色度抠像（Chroma Key）**：
   - 在 IDT 之后、Look LUT 之前执行绿幕/蓝幕色度键控（色度距离、容差/柔化、溢色抑制 Despill、边缘羽化与垃圾遮罩），输出线性预乘 Alpha 进入合成管线。

---

## P1-6：图形/视觉与音视频算法插件体系（Graphic & AV Algorithms）

### 背景与动机
人像抠图、目标跟踪/稳像、OCR、语音降噪与 STT/TTS 等高阶算法涉及大模型权重与平台专有 NPU 框架，需要同时兼顾跨平台一致性、安装包体积与严格商用许可合规（详见 [platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md) 与 [external_plugin_design.md](external_plugin_design.md)）。

### 核心交付
1. **统一外部算法插件边界与许可合规门禁**：严守代码与模型权重“双许可”绿灯基线（零 GPL / CC-BY-NC 污染核心引擎）；
2. **视觉/图形算法优先接入**：优先对接平台原生免费框架（Apple Vision / WinML-DirectML / Android ML Kit-LiteRT / OHOS Core Vision Kit）及可商用跨平台推理后端（ONNX Runtime / OpenCV），逐步落地主体/人像抠图、目标跟踪与稳像配准、画面 OCR 识别；
3. **音频智能算法协同**：对接语音降噪/人声分离、词级时间戳 STT（驱动自动字幕与文稿粗剪）与 TTS 配音插件钩子。

---

## P1-7：`inspect-video` 视觉与动效诊断增强（Visual Overlay & Onion-Skin）

### 背景与动机
多模态大模型（VLM）在无头看片验收时擅长定性发现排版异常（如字幕重叠、花字遮脸、标题越界），但在同屏存在多个图层时容易将画面元素与草稿 `clip_id` 错配，且静态单帧抽检天然难以感知“关键帧运动曲线是否顺滑”。参考 `fframes`（`frame --ids` / `onion`）的分级自检漏斗，宏观巡检（`--contact-sheet`）保持画面干净以利整体审美判断，而在 **Agent 微观下钻与动效核验环节** 按需提供图层锚点框与洋葱皮运动轨迹。引擎底层已具备纯 CPU 线程安全的 `YACutEditor::query_layer_bounds(pts)`（含文字真实字形紧凑 `content_rect` 旋转 OBB），可低成本在 CLI 抽帧出口统一扩展。

### 核心交付
1. **CLI 按需视觉叠层与局部放大**（`src/yacut/cli/cmd_media.cpp`）：
   - `yacut inspect-video <draft.json>` 新增 `--show-bounds`（绘制当前时刻各可见 Clip 的彩色 OBB 外框与 `clip_id` 角标）、可选 `--safe-area <preset>`（叠加抖音 9:16 / B站 16:9 / 小红书 3:4 等平台避让安全区虚线框）与 `--crop <x,y,w,h>` 局部裁切放大；
   - 默认不开启，确保常规 `--contact-sheet` 审美巡检画面零遮挡；与 P1-3 Review Deck 人类交互端（走 Web 前端 SVG/Canvas 按需叠层、不污染视频流像素）共享同一套 `query_layer_bounds(pts)` 几何真值。
2. **图像锚点 + JSON 数值双通道输出**：
   - 开启 `--show-bounds` 且启用 `--json` 时，同步在返回 JSON 中附带该帧所有可见图层的 `clip_id`、`track_id`、`layer` 与归一化包围盒顶点/中心坐标，实现“图上看空间遮挡关系 + JSON 里读精确坐标”，支撑 Agent 一轮算准修订偏移量并同步写入 `YACut-plugin` Skill 验收规范。
3. **洋葱皮运动轨迹合成图（`--onion <start_ms:end_ms:count>`）**：
   - 将指定时间窗口内的 `N` 帧按递增不透明度（或残影轨迹）叠合至单张快照，供多模态 Agent 一眼核验关键帧缓动速率（是否机械匀速、过冲或停滞）、位移方向与多元素错峰（stagger）间距，弥补静态单帧无法看清运动物理手感的盲区。
4. **指定时刻/区间拼图（解除 `--contact-sheet` 与 `--at` / `--range` 互斥）**：
   - 支持 `--contact-sheet <CxR>` 搭配 `--at <t1,t2,...>`（多时间点列表）或 `--range <start:end:step>`，把转场前/中/后连续采样或 Step 6 全部事件自检点一次性拼成单张网格图，节省多模态 VLM 逐张读图的上下文开销。

---

## P1-8：Agent CLI 实测摩擦消解（鼓点/BPM 检测 + `export --lufs` + 随包外部 `.yafx` 扩充与强校验）

### 背景与动机
真实 Agent 端到端实测表明：除了已立即修复的引擎防翻车护栏（`video/image` 中心锚点缩放、随包 SIL OFL 中英默认兜底字体与全语种系统字体回落、未知/错位字段强校验，以及移除引擎二进制内硬编码转场、统一外部 `.yafx` + 无包硬切兜底）外，当前 CLI 在音乐卡点、响度覆盖与随发行包预置的外部 `.yafx` 特效库丰富度上仍存在三处影响成片上限的工具摩擦。

### 核心交付
1. **`yacut audio analyze` 音乐节拍与能量突变检测（`src/yacut/editor/media_audio_analyze.cpp`）**：
   - 在现有 LUFS、True Peak、100ms RMS 波形与静音段基础上，引入纯 C++ 零外部依赖的 **Spectral Flux Onset + 自相关 BPM / Beat Grid 与 Drop 能量跃迁检测**，在 `audio analyze --json` 中新增 `estimated_bpm`、`beat_timestamps_ms[]` 与 `energy_drops_ms[]`，支撑 9:16 竖屏混剪与品牌片精确到毫秒级对齐真实鼓点。
2. **`yacut export --lufs <target|none>` 显式响度覆盖与文档示例对齐（`src/yacut/cli/cmd_draft.cpp`）**：
   - 为 `yacut export` 增加 `--lufs <number|none>` 选项（如 `--lufs -14`、`--lufs -16`、`--lufs none`）以按需覆盖 Preset 默认响度策略；同步将仓库 `README.md` / `README.en.md` 快速上手示例从不做响度归一的 `web_compat_h264` 切换为含 `-14 LUFS` 归一的标准交付预设（如 `youtube_1080p_sdr`）。
3. **官方随包外部 `.yafx` 库扩充与未注册特效包强校验（衔接 `P0-2`）**：
   - 引擎本体保持零内置硬编码 `.yafx`（无有效包时直接硬切兜底）；在 `P0-2` 内置运行期 `glslang + SPIRV-Cross`（`inline_effect` / `yacut effect pack`）完成前，将通用高质量外部 `.yafx` 转场与滤镜（如 `cross_dissolve.yafx`、`burn_wipe.yafx`、`glow_burn_wipe.yafx`、`retro_prism.yafx`、`text_neon_fire.yafx` 及方向擦除/闪白等基础包）随预编译发行包 `share/yacut/effects/` 一并分发；
   - 收紧 `draft_validator` 与 `draft_compiler`：当草稿 `transitions[].asset` 或 `clips[].effects[].asset` 引用了既不在 `assets{}` 中声明、也未在外部/运行时 `EffectPackageRegistry` 注册的包 ID 时，在 `yacut validate` 阶段直接报 `UNKNOWN_EFFECT_ASSET` error，消除“运行期静默回退硬切仅留一行 warning”的隐性降级。

---

## P2 后续备选池（按需排期）

以下能力已有清晰边界，在完成上述 P0/P1 主线后按产品诉求择机推进：
- **剪辑风格反向萃取沉淀（Style Extraction Meta-Skill，受小红书 `FireRed-OpenStoryline` `create_profile_style_skill` 启发）**：当用户在 Review Deck 经多轮批注把一条成片调校满意后，支持 Agent 从当前草稿拓扑、参数分布与修改历史中反向提炼出用户的节奏偏好、叙事结构、字幕/花字克制度与混音习惯，一键生成并沉淀为本地可复用的专属风格模板 `SKILL.md`；
- **外挂 `subtitle` 轨局部字词样式与局部 `.yafx` 特效支持**：在保留外挂 `.srt` / `.vtt` / `.asr.json` 字幕轨轻量挂载（`params.tracks.<id>.text_style` 全局样式）的同时，支持按句（Cue ID / 时间区间）或关键词规则在外挂字幕轨上声明局部 `spans[]` 高亮及局部 `[start, end)` `.yafx` GPU 特效覆盖，无需将整条字幕轨展开为数百个视频轨 `type: "text"` 片段；
- **程序化 2D 矢量与 `spring()` 动效**：`EffectKind::generator` + Lua 2D `DrawList` → ThorVG 光栅化 + 闭式弹簧曲线（详见 [motion_graphics_and_remotion_research.md](motion_graphics_and_remotion_research.md)）；
- **音频进阶与无听觉 Agent 混音诊断 CLI**：
  - 底层能力：Audio Ducking 自动闪避（含 `< 0.8 s` 短气口迟滞防抽吸）、混音热路径 SIMD/`vDSP` 向量化、WAV >4 GB RF64 支持、STT/TTS 外部插件桥接；
  - 面向无听觉 Agent 的混音自检（受 `fframes` `audio at` / `analyze-audio` 启发）：新增 `yacut audio at <ms[,ms...]> --json`（输出指定时刻所有活跃音轨、源文件偏移、包络增益及 Ducking 后的实际合成电平快照），以及 `yacut audio analyze <draft.json> --waveform <out.png> --json`（生成叠合双声道波形、短时 LUFS 曲线、视频切点竖线与 SFX 落点刻度的可视化混音诊断图，并在 JSON 中输出 LRA 响度动态范围 `4–10 LU` 达标检查、跨场次人声响度一致性 `<= 2 LU` 偏差告警与非预期静音空洞 `silent_ranges` 报告）；
- **移动端进阶与鸿蒙 NEXT**：Android `AHardwareBuffer` 外部纹理零拷贝与 `AImageDecoder`、移动端硬件 sRGB 线性工作纹理与无 OCIO 精简内置 Log/ODT、鸿蒙 NEXT 原生后端；
- **高阶 NLE 工程与物理机回归**：复合片段草稿入口、增量编辑/Undo-Redo、代理媒体（Proxy Media）、物理 Linux GPU/VA-API/ALSA 与 Windows 物理 HDR 显示器实机回归。

---

## 待修引擎 Bug（Known Bugs）

### [Bug] `suspend(SuspendLevel::light)` → `resume_player()` 后调用 `play()` 卡死
- **发现时间**：2026-12-29（WorkBuddy `preview-server` 短连 `load` 断开 → 网页重连 `play` 路径复现）
- **定位**：[`src/yacut/editor/player.cpp:361`](../src/yacut/editor/player.cpp#L361) 在 `YACutPlayer::Impl::shutdown(bool preserve_shared_pipeline)` 中，无论 `preserve_shared_pipeline` 为真还是假，都无条件执行了 `session_->graph->abort_in_flight(/*permanent=*/true)`；当 `suspend(light)` 经 `detach_target()` 走 `preserve_shared_pipeline=true` 保留共享管线后，再次 `resume_player()` 并调用 `play()` 时会卡死在管线/音频预卷阶段（不返回且阻塞调用线程）。
- **复现步骤**：加载含音轨素材（如 `BigBuckBunny-720p-av.mp4`）→ `attach_surface`（带 `DesktopAudioOutput`）→ `suspend(SuspendLevel::light)` → `resume_player(...)` → `play()`。
- **当前临时规避**：`apps/yacut_cli/preview_server/preview_session.cpp` 在 WS 断开归零时仅 `player.pause()`，不再触发 `suspend(light)` / `resume_player()`。
- **根治方向**：`shutdown(preserve_shared_pipeline)` 中改为 `abort_in_flight(/*permanent=*/!preserve_shared_pipeline)`（并检查 `AudioPipeline` / `VideoPipeline` 在 `sync_epoch` 恢复时的 abort 复位），同时补充 `suspend(light) -> resume_player -> play`（含真实音轨）的回归单测。
