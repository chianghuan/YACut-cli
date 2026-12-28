# YACut.CLI 下一阶段工作重点（Next Priorities）

> **基线日期**：2026-12-29（基于 `master` 最新基线，已完成六端原生代码底座含鸿蒙 OHOS、色彩科学、文字字幕 Phase 1A/1B、`.yafx` 多 Pass GPU 特效、生命周期恢复 Phase 1–4、断点无损续导、SDK 内嵌 CLI 解释器，以及 **YACut Review Deck + `yacut preview` 纯 CLI 审片闭环 + 三件套生态 `YACut-cli` / `YACut-plugin` / `YACut-craft`**）
> **定位**：随着引擎底层、全端底座与三件套 Agent 审片闭环全面成型，下一阶段的核心目标聚焦于 **“打通外部用户一键安装分发（Prebuilt Releases） + 落地 AI 实时 Shader 创作（`inline_effect`） + Review Deck `hit_test` 精准拾取”**。
> **关联文档**：[roadmap.md](roadmap.md)、[decode_session_audit.md](decode_session_audit.md)、[decode_session_refactor_design.md](decode_session_refactor_design.md)、[advanced_color_grading_design.md](advanced_color_grading_design.md)、[platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md)、[external_plugin_design.md](external_plugin_design.md)、[draft_v1_schema_guide.md](draft_v1_schema_guide.md)、[effect_package_design.md](effect_package_design.md)、[preview_reviewer_requirements.md](preview_reviewer_requirements.md)、[motion_graphics_and_remotion_research.md](motion_graphics_and_remotion_research.md)

---

## 优先级总览

| 优先级 | 工作项 | 核心目标 | 杠杆与价值 |
| :---: | :--- | :--- | :--- |
| **P0-1** | **官方 Agent 三件套与审片闭环（✅ 核心落地 / 🟡 待预编译发版）** | `YACut-plugin`（14 平台纯 CLI 零 MCP Skill + AGY MCP App）+ `YACut-craft`（审美护栏/分镜节奏/4 套行业模板）+ `yacut preview` 两阶段休眠保活 & 三阶段实时状态条 | 本地闭环已全部跑通；**下一步关键前置是发布 `YACut-cli` 跨平台预编译包（GitHub Releases / Homebrew / Scoop）** 与端到端评测/提审 |
| **P0-2** | **内置运行期 Shader 编译器 + `inline_effect`（⏭️ 下一核心主线）** | 静态内嵌 `glslang` + `SPIRV-Cross`，支持 AI 实时生成 GLSL 字符串直接编译绑定到 `EffectOp`，零外部工具 | 补齐“本地无现成特效 → AI 现场编写并运行 → 验收固化为 `.yafx`”的终极闭环 |
| **P0-3** | **DecodeSession 审计缺陷修复与分层状态机重构 + `player.cpp` 挂起恢复 Bug** | 按 [decode_session_audit.md](decode_session_audit.md) 与 [decode_session_refactor_design.md](decode_session_refactor_design.md) 重构 `RealClipDecodeSession`（1 主 + 2 子正交状态机、5 桶线程所有权归并、逐帧自描述元数据、消除 UAF/Data Race/同池死锁与 `CB-01~CB-04`），并顺手修复 `player.cpp:361` `suspend(light)->resume->play` 死锁 | 根治解码会话底层并发与生命周期隐患，并为未来多路照片墙/视频墙与审片台高并发打牢底座 |
| **P1-3** | **YACut Review Deck 进阶（`hit_test` 拾取 + 时间轴缩略图 + A/B 对比）** | 接通引擎 `hit_test` / `query_clip_bounds` 实现画布点选高亮与 `clip_id` 附着便签；新增独立 HTTP 时间轴缩略图（视口 LIFO 取消 + I-Frame CPU 软解 + 磁盘缓存），并规划多宫格照片墙/视频墙分级解码策略 | 让 AI 修改从模糊坐标升级为精确对象级修改，同时安全承载时间轴缩略图与多路画格并发 |
| **P1-4** | **`MaskApplyOp` 遮罩与调节层** | 替换 `eval_mask_apply` 透传占位，落地 GPU Alpha/Luma 遮罩、跨轨蒙版与调节层 | 补齐短视频与动态图形（文字镂空、圆角卡片裁视频、局部调色）最后一块高频视觉短板 |
| **P1-5** | **高级色彩能力与色度抠像（Color Grading & Chroma Key）** | 落地 Log/Oklab 空间高阶直方图调色（色阶/曲线、镜头间 Shot Match、自动曝光/白平衡、CLAHE 去雾、防闪烁 2-Pass/LUT 策略）与绿/蓝幕 Chroma Key（含 Despill 与羽化，详见 [advanced_color_grading_design.md](advanced_color_grading_design.md)） | 为 AI 自动成片补齐多机位统一影调、参考图一键仿色与专业绿幕合成能力 |
| **P1-6** | **图形/视觉与音视频算法插件体系（Graphic & AV Algorithms）** | 按 [platform_av_algorithm_matrix.md](platform_av_algorithm_matrix.md) 与 [external_plugin_design.md](external_plugin_design.md) 的商用许可红线，通过外部算法插件/平台原生框架接入人像与主体抠图（Alpha Matting）、目标跟踪/稳像配准、OCR 与语音降噪/STT/TTS | 严守核心引擎零 GPL/CC-BY-NC 污染，按需扩展高阶视觉/音频智能剪辑能力 |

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

## P1-3：轻量审片台 `--watch` 热重载 + 画布点选拾取 + 时间轴缩略图

### 背景与动机
需求已在 [preview_reviewer_requirements.md](preview_reviewer_requirements.md) 定稿，且底层 `YACutEditor::load()` L1/L2/L3 降级热更、`update_params()` 和线程安全 `hit_test()` / `query_clip_bounds()` 均已实现，仅差桌面预览宿主最后一公里接线。

### 核心交付
- **`--watch <draft.json>` 毫秒级热重载**（`apps/preview_common/` + `apps/macos_preview/` + `apps/windows_preview/`）：文件变更防抖监听、L1 参数变更零停播热刷、L2/L3 变更保持当前播放头自动重刷首帧、校验失败时在 HUD 保留旧画面并展示结构化错误；
- **逐帧步进与画布点选拾取**：点击画布触发 `hit_test()` 高亮选中框，一键复制 `clip_id + track_id + 时间码 + 归一化坐标/包围盒` 剪贴板片段，直接贴给 AI 精准微调。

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

## P2 后续备选池（按需排期）

以下能力已有清晰边界，在完成上述 P0/P1 主线后按产品诉求择机推进：
- **程序化 2D 矢量与 `spring()` 动效**：`EffectKind::generator` + Lua 2D `DrawList` → ThorVG 光栅化 + 闭式弹簧曲线（详见 [motion_graphics_and_remotion_research.md](motion_graphics_and_remotion_research.md)）；
- **音频进阶**：Audio Ducking 自动闪避、混音热路径 SIMD/`vDSP` 向量化、WAV >4 GB RF64 支持、STT/TTS 外部插件桥接；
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
