# YACut 转场与特效资源包（`.yafx`）MVP 架构设计

> **状态**：Phase 1–5 全部完成（已合入 `master` 并完成 macOS Metal / Windows Vulkan 跨平台验收与安全审计加固）  
> **日期**：2026-12-19  
> **关联文档**：[draft_v1_design.md](draft_v1_design.md) · [draft_implementation_plan.md](draft_implementation_plan.md) · [render_plan_architecture.md](render_plan_architecture.md) · [color_management.md](color_management.md)

---

## 1. MVP 目标与核心需求

以一个**特定交叠转场特效包**（例如「噪声燃烧/光斑擦除转场 `burn_wipe.yafx`」：2 路视频输入 + 1 张包内噪声图 + 1 段 Lua 转换脚本）为 MVP，搭建 YACut 动态特效/转场的基础设施，满足以下 9 项核心约束：

1. **可下载、可动态加载**：标准单文件归档（`.yafx`），支持远程下载落盘后热注册使用，开发期支持裸目录直读。
2. **交叠转场（L2）**：两片段在时间线交叠触发双路解码与转场合成。
3. **任意可调转场时长（L2）**：支持配置总交叠时长 `duration` 与剪辑点对齐比例 `alignment`（确定前后各占多少），并通过越界策略在理论上支持任意时长。
4. **参数由包定义且支持关键帧**：草稿可配置参数来自特效包声明，凡 `core::AnimValueType` 支持的类型均支持关键帧曲线。
5. **Shader 输入接头动态理解**：纹理槽位（A/B 视频 + 包内素材等）与 Uniform 布局全部从特效包元数据动态解析，零硬编码。
6. **包内图片素材**：特效包可自带遮罩/噪声/LUT/光斑等图片，由渲染器加载为只读 GPU 纹理参与着色。
7. **跨平台预编译 Shader**：兼顾 macOS / iOS（Metal）与 Android / HarmonyOS / Windows / Linux（Vulkan），离线工具链与端侧加载清晰解耦。
8. **严格 L2 / L1 分层**：除时长与拓扑归属 L2 外，所有视觉属性与关键帧归属 L1（播放态热更零 rebuild，暂停态即时刷静帧）。
9. **微型脚本引擎（Lua 5.4）**：允许特效作者编写轻量沙箱脚本，将草稿业务参数加工转换为底层 Shader Uniforms（例如 1 个用户滑块派生出 3 个 Shader 参数）。

---

## 2. 总体架构与数据流

```mermaid
flowchart LR
    subgraph L3["L3 重资源层 (assets{})"]
        PKG[".yafx 资源包<br/>manifest + shaders + assets + lua"]
        REG["EffectPackageRegistry<br/>校验 / 缓存不可变快照"]
        PKG --> REG
    end

    subgraph L2["L2 拓扑骨架层 (tracks[].transitions[])"]
        TR["DraftTransition<br/>from/to, duration, alignment, layout, overflow"]
        COMP["compile_draft()<br/>展开交叠窗口 → Timeline + RenderPlan"]
        TR --> COMP
    end

    subgraph L1["L1 热更参数层 (params.effects[id])"]
        ANIM["AnimTrack&lt;T&gt; 关键帧曲线<br/>时间域: 归一化 progress ∈ [0,1]"]
        VER["EffectParamsVersion<br/>原子不可变快照"]
        ANIM --> VER
    end

    subgraph RT["运行期帧求值 (eval_transition)"]
        EVAL["1. 求值 AnimTrack(progress)<br/>→ EvaluatedValue 表"]
        LUA["2. Lua 5.4 纯函数沙箱<br/>eval(sys, params) → uniforms"]
        PACK["3. 按 reflection 偏移表<br/>打包 std140 UBO + 绑定 N 路纹理"]
        GPU["4. hal::ICustomShaderRenderer<br/>Metal / Vulkan 全屏绘制"]
        EVAL --> LUA --> PACK --> GPU
    end

    REG --> COMP
    REG --> RT
    COMP --> EVAL
    VER --> EVAL
```

---

## 3. 核心设计决策

### 3.1 转场区间 SSOT：草稿语义层 vs 运行时交叠层

#### 业界主流模式对比

| 模式 | 典型代表 | 做法 | 优点 | 缺点 |
| :--- | :--- | :--- | :--- | :--- |
| **物理交叠 SSOT** | Premiere / Resolve 底层 IR、YACut 当前 `Timeline` | `clips[]` 坐标本身物理重叠，`transition` 仅标记重叠区特效 | 引擎查询极简，音画交叠与总时长天然自洽 | UI/Agent 增删或改转场时长时必须手动重算前后片段坐标及波纹偏移，极易出错 |
| **逻辑剪辑点 + 声明式转场 SSOT** | **剪映/CapCut、Final Cut Pro (FCPXML)、OpenTimelineIO (OTIO)** | `clips[]` 存干净拼接坐标，`transitions[]` 独立声明 `pre` / `post`（OTIO 称 `in_offset` / `out_offset`），由编译器展开为交叠 | 增删转场零坐标污染；调整时长只改 1 个对象；天然表达“前取多少、后取多少” | 需要编译期展开逻辑，并明确区分「吃余量」与「挤压总时长」两种语义 |

#### YACut 选定方案：**分层 SSOT（已定稿：`duration + alignment` 严谨语义）**

- **草稿 JSON（面向 UI / Agent / 持久化）采用「声明式转场 SSOT」**：
  - `clips[]` 保存干净的逻辑拼接坐标（如 A `[0, 3000)`，B `[3000, 6000)`，剪辑点 $t_{\text{cut}} = 3000$）；
  - `track.transitions[]` 是转场时长与对齐方式的唯一真值（L2），**严格无冗余字段**：
    ```json
    {
      "id": "tr_1",
      "from_clip": "c1",
      "to_clip": "c2",
      "asset": "fx_burn",
      "duration": 1200,
      "alignment": 0.5,
      "layout": "handle",
      "overflow": "freeze_edge"
    }
    ```
    - **`duration`**：合成后的总交叠时长（毫秒，必须 $> 0$）。
    - **`alignment` $\in [0.0, 1.0]$**（默认 `0.5`，仅 `layout: "handle"` 生效；解析期 clamp 至 $[0.0, 1.0]$）：原始剪辑点 $t_{\text{cut}}$ 落在 `duration` 区间内的比例，确定性导出：
      - $\text{pre} = \text{round}(\text{duration} \times \text{alignment})$（转场窗口在 $t_{\text{cut}}$ 之前占多少）；
      - $\text{post} = \text{duration} - \text{pre}$（转场窗口在 $t_{\text{cut}}$ 之后占多少）；
      - `0.5` = Center on Cut（居中对分）、`1.0` = End at Cut（全在剪辑点前）、`0.0` = Start at Cut（全在剪辑点后），恒满足 $\text{pre} + \text{post} = \text{duration}$ 且零矛盾。
    - **`layout`（两种展开模式）**：
      1. `handle`（默认，Premiere / FCP / OTIO 模式）：**不改变总时长和后续片段位置**。交叠窗口为 $[t_{\text{cut}} - \text{pre},\; t_{\text{cut}} + \text{post})$，A 向后延展 `post`、B 向前延展 `pre`（借用源素材余量），整段 `duration` 内 A 与 B 全程同时存在：
         ```text
         原始硬切: A [0, 3000) | B [3000, 6000)   (cut = 3000)
         展开结果 (duration=1200, alignment=0.5 → pre=600, post=600):
         A: |=== 0..2400 ===|== A原有尾600 ==|++ A向后延展600 ++|
         B:                 |++ B向前延展600 ++|== B原有头600 ==|=== 3600..6000 ===|
                            |<----- 1200ms A与B全程同时存在 ----->|
                           2400            3000            3600
         ```
      2. `ripple`（剪映/短视频模式）：**不借用余量，缩短总时长**。A 保持 $[t_{A,0}, t_{\text{cut}})$，B 及后续同轨片段整体左移 `duration`，交叠窗口为 $[t_{\text{cut}} - \text{duration},\; t_{\text{cut}})$（忽略 `alignment`）：
         ```text
         展开结果 (duration=1200 → 总时长 6000 缩为 4800):
         A: |== 0..1800 ==|==== A原有尾1200 ====|
         B:               |==== B原有头1200 ====|== 3000..4800 ==|
                          |<-- 1200ms 全程存在 -->|
                         1800                  3000
         ```
    - **`overflow`（理论上支持任意时长的保障）**：当 `handle` 模式下所需余量超出源片实际长度 `[0, media_duration)` 时（含 `speed` / `reversed` 换算后的源时刻，按 `signed_rate = reversed ? -speed : +speed` 外推）：
      - `freeze_edge`（默认）：超出源边界时将采样时刻 clamp 至 `[0, media_last_pts]` 定格首/尾帧，理论上支持任意长转场；
      - `transparent`：沿用现有方案 B 语义，越界返回透明 EOS；
      - `loop`：对源时长取模循环采样。
    - **边界与拓扑不变量（`compile_draft()` 校验）**：
      - `from_clip` 与 `to_clip` 必须在同一视频轨且逻辑相邻（`from.timeline_end_ms == to.timeline_start_ms`）；
      - 在 `ripple` 模式下，`duration` 不得超过 `min(dur(A), dur(B))`（否则相邻转场会吞噬整个片段），超出时 clamp 并报 warning；
      - 同一片段左右两端若各挂一个转场，两个展开后的交叠窗口不得互相重叠（防止单轨出现 3 路片段同时交叠），否则按比例/先后裁剪并报 warning。
  - **缺省兜底**：引擎内不含硬编码内置转场；若草稿未写 `transitions[]` 但同轨两片段物理交叠，或转场未绑定有效外部 `.yafx` 包，视频侧直接执行 `hard_cut` 硬切兜底（`cross_dissolve` 亦统一作为外部 `cross_dissolve.yafx` 包提供）。
- **运行时 `Timeline`（面向渲染/音频管线）保持「物理交叠」**：
  - `compile_draft()` 将声明式转场确定性展开为 `Timeline` 中的物理交叠 `Clip` 与 `TransitionSpec`；
  - **伴随音频同步规则**：视频轨 `handle` / `ripple` 展开后，伴随音频（`clip.has_audio == true`）**必须使用同一份展开后的 `Clip` 时间窗**，并在交叠区间自动为 A 施加 `fade_out = max(clip_a.fade_out, duration)`、为 B 施加 `fade_in = max(clip_b.fade_in, duration)`，保证音画严格对齐、零爆音；
  - **`overflow` 底层传递路径（防偏差红线）**：`DraftTransition::overflow` 映射到 `core::EdgeOverflowPolicy { transparent, freeze_edge, loop }`，经 `Timeline::Clip` → `ClipDecodeOp` 传递到 `eval_clip_decode()`，由解码算子按 `media_duration` 对 `source_ts` 做 `clamp`（`freeze_edge`）或取模（`loop`）。**严禁**在 `TransitionOp` 中缓存上一帧来模拟定格（会破坏 Scrub 与随机跳帧确定性）。
  - 下游 `Timeline::query()`、音频交叉淡化、Scrub、预热、导出全部复用既有成熟机制，零架构破坏。

#### 输入变速与时间伸缩转场边界

1. **输入片段本身带变速（`speed` / `reversed` / 未来 `speed_curve`）——MVP 原生支持**：
   - 设片段有符号速率 $\text{rate} = \text{reversed} \ ? \ -\text{speed} : +\text{speed}$；
   - **`ripple` 模式**：A 保持原样；B 及后续片段仅 `timeline_start` 整体左移 `duration`，`source_in`/`source_out`/`speed`/`reversed` 不变，交叠期按各自 `warp()` 自然播放；
   - **`handle` 模式**：A 源终点外推 $\text{source\_out}' = \text{source\_out} + \text{post} \times \text{rate}_A$，B 源起点外推 $\text{source\_in}' = \text{source\_in} - \text{pre} \times \text{rate}_B$；越界时统一落入 `overflow` 策略（对正放/变速/倒放一致）；未来接入 `speed_curve` 时按边界瞬时速率 $v_A(1)$ / $v_B(0)$ 线性外延保证速度连续。
2. **时间伸缩转场（转场自身改变 A/B 播放速度）——与视觉层正交解耦**：
   - `.yafx` Shader/脚本专注**像素/空间层**，**严禁**在渲染期拉取任意历史/未来帧（破坏 `RenderPlan` 单帧确定性与预热预算）；
   - **MVP 策略**：通过「片段自身变速（及 Phase F `speed_curve`）+ 剪辑点 `.yafx` 视觉转场」正交组合表达；
   - **未来扩展**：Phase F 后可在 `manifest.json` 预留可选 L2 声明 `time_remap`（`AnimTrack<double>`），由 `compile_draft()` 在编译期复合进 `Timeline::warp()`，全管线零破坏。

---

### 3.2 跨平台预编译 Shader 方案、工具链与移动端兼容性

#### SPIRV-Cross 简介

**SPIRV-Cross** 是 Khronos Group 官方维护的开源 C++ 库与命令行工具（Apache 2.0 / MIT），在跨平台图形管线中承担两大核心职责：
1. **以 SPIR-V 为统一 IR 的跨语言转译**：将 `glslangValidator` / `glslc` 编译出的标准 SPIR-V 二进制无损转译为 **MSL (Metal Shading Language)**、HLSL、GLSL、ESSL（OpenGL ES），自动处理 Vulkan/Metal 坐标系（Y 轴）差异、绑定槽位重映射和 `std140` 内存对齐。
2. **静态反射（Reflection）**：直接从 SPIR-V 字节码解析出所有 Uniform 成员的 `name`、`type`、`offset`、`size` 以及所有 Sampler/Texture 的 `binding` 槽位号，一键导出 JSON 写入 `manifest.json`，彻底消灭端侧运行时反射开销。

#### 工具链运行平台与移动端产物兼容性

| 阶段 | 工具 | 支持的打包宿主机平台 | 产出物 | 目标端兼容性 |
| :--- | :--- | :--- | :--- | :--- |
| GLSL 450 → SPIR-V | `glslangValidator` / `glslc` | Linux / macOS / Windows | `main.spv` (SPIR-V 1.0/1.3) | **一份 `.spv` 通吃所有 Vulkan 平台**：Android (API 26+ / Vulkan 1.0+)、HarmonyOS NEXT、Windows、Linux（只要禁用桌面专属扩展如 `float64` / Geometry Shader） |
| SPIR-V → MSL + 反射 | `spirv-cross` | Linux / macOS / Windows | `main.metal` + `reflection.json` | 生成标准 Metal 2.3+ 源码，跨 macOS / iOS / iPadOS / Simulator 通用 |
| MSL → `.metallib` | `xcrun metal` + `xcrun metallib` | **macOS**（Xcode CLT）；Windows 可装 Apple Metal Dev Tools；**Linux 无官方编译器** | `macos.metallib` / `ios.metallib` | **关键注意**：macOS 与 iOS 真机、iOS Simulator 的 `.metallib` **不能混用**，需按 SDK 目标分别编译 |

#### 四种 Shader 分发方案对比

| 方案 | 包内 Shader 产物 | 移动端 & 跨平台兼容 | 首帧编译延迟 | CI/打包机要求 | 综合评价 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **A. 全离线多目标预编译（单包多产物）** | `main.spv` + `macos.metallib` + `ios.metallib` | 全平台原生加载，兼容最好 | **0 ms** | 需 macOS（或 Win+Metal Tools）编 metallib | 包增约 30–80 KB；追求零首帧卡顿的首选 |
| **B. 离线预编译 + 按平台分包下发** | 服务端裁剪，每端只下发本平台二进制 | 全平台原生加载 | **0 ms** | 同方案 A + 服务端分发策略 | 大规模线上分发终极形态；**与方案 A 共用同一套 `manifest` 索引，客户端零改动平滑切换** |
| **C. 混合方案（`.spv` + 离线转译的 `.metal` + 端侧 `MTLBinaryArchive` 缓存）** | `main.spv` + `main.metal`（由 SPIRV-Cross 离线生成） | **极佳**：单份 `.metal` 通吃 macOS / iOS 真机 / Simulator / 未来 Apple 芯片；Android/Win/Linux 吃 `.spv` | Vulkan **0 ms**；Apple 首次加载 **5–20 ms**，后续命中磁盘缓存 **0 ms** | **纯 Linux CI 即可全自动打包**，无需 Mac 构建机 | **工程性价比最高**，完全消除端侧 SPIRV-Cross 依赖与多目标 metallib 碎片 |
| **D. 仅发 `.spv`，端侧集成 SPIRV-Cross 转译** | 仅 `main.spv` | 依赖端侧转译器质量 | Apple 首次 10–30 ms | 纯 Linux CI | 端侧需引入 SPIRV-Cross 增大包体，不如方案 C 直接离线转好 `.metal` |

> **推荐路径**：
> - `manifest.json` 的 `shaders` 块同时支持声明预编译二进制（`vulkan_spv`、`metal_macos_lib`、`metal_ios_lib`）与离线转译的回退源码（`metal_msl`）。
> - **加载优先级**：Apple 端优先加载匹配当前平台/架构的 `.metallib`（方案 A/B，0ms）；若包内未附带对应目标的 `.metallib`（如纯 Linux CI 产出的包或 iOS Simulator），自动回退加载 `metal_msl` 并写入本机 `MTLBinaryArchive` 持久化缓存（方案 C）。
> - **效果**：一套加载器代码同时兼容方案 A、B、C，既有离线零延迟上限，又有纯 Linux CI 与全 Apple 设备无缝兜底。

#### 跨平台版本基线与四道门禁约束

引擎运行时 C++ 侧（[vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp)）保持**向下兼容 Vulkan 1.1/1.0、设备支持 1.2 时自动开启可选 `timelineSemaphore`**；而 **Shader 产物与 `.yafx` 资源包** 通过以下四道硬门禁强制锁死在全端通用子集内：

1. **编译期目标版本锁定**（CMake 与 `.yafx` 打包脚本）：
   - Vulkan：`glslangValidator -V --target-env vulkan1.1 --target-env spirv1.3`（需兼容最老 Vulkan 1.0 设备时可收紧为 `--target-env vulkan1.0`）。
   - Metal：`spirv-cross --msl --msl-version 20300`（MSL 2.3，覆盖 iOS 14+ / macOS 11+）；离线编译 `.metallib` 时显式指定 `-std=macos-metal2.3 -mmacosx-version-min=11.0` 与 `-std=ios-metal2.3 -mios-version-min=14.0`。
2. **打包期静态校验与能力白名单**：
   - 运行 `spirv-val --target-env vulkan1.1 main.spv` 做严格规范校验；
   - 扫描 SPIR-V 的 `OpCapability` / `OpExtension`：仅允许基础 `Shader`（及基础采样）能力，**禁止** `Float64`、`Int64`、`Geometry`、`Tessellation`、`Bindless / RuntimeDescriptorArray`、`Subgroup*` 等非全端通用扩展；
   - 校验资源配额：单 Pass UBO ≤ 16 KB、纹理绑定数 ≤ 8（留足移动端 `maxPerStageDescriptorSampledImages` 最低保底 16 的安全余量）。
3. **端侧加载期运行时校验（防非法第三方包）**：
   - `EffectPackageRegistry` 加载外部 `.yafx` 时，用纯 C++ 解析 `.spv` 头部（Magic `0x07230203`、Version ≤ `0x00010300`）并扫一遍 `OpCapability` (opcode 17) / `OpExtension` (opcode 10) 白名单；不合规则返回 `unsupported_format` 并直接回退硬切（`hard_cut`）兜底，防止劣质包触发移动端驱动崩溃。
4. **CI 自动化验证**：
   - CI 启用 `VK_LAYER_KHRONOS_validation` 配合软光栅 Vulkan 驱动（Lavapipe / SwiftShader）执行测试，自动拦截越界版本特性与描述符绑定错误。

---

## 4. `.yafx` 资源包规范

### 4.1 目录结构

```text
burn_wipe.yafx (ZIP 归档，开发期允许裸目录)
├── manifest.json             # 包元信息、参数 Schema、Shader 接头、脚本入口
├── shaders/
│   ├── main.spv              # Vulkan SPIR-V 预编译片段着色器
│   ├── main.macos.metallib   # (可选) macOS 预编译 Metal 库
│   ├── main.ios.metallib     # (可选) iOS 预编译 Metal 库
│   └── main.metal            # (可选) SPIRV-Cross 离线转译的 MSL（作为跨 Apple 兜底）
├── assets/
│   └── noise_mask.png        # 包内图片素材
└── scripts/
    └── eval.lua              # (可选) Lua 5.4 参数转换脚本
```

### 4.2 `manifest.json` 示例

```json
{
  "schema_version": 1,
  "id": "com.yacut.transition.burn_wipe",
  "version": "1.0.0",
  "kind": "transition",
  "entry_shader": {
    "vulkan_spv": "shaders/main.spv",
    "metal_macos_lib": "shaders/main.macos.metallib",
    "metal_ios_lib": "shaders/main.ios.metallib",
    "metal_msl": "shaders/main.metal",
    "entry_point": "frag_main"
  },
  "script": {
    "engine": "lua54",
    "entry": "scripts/eval.lua",
    "function": "eval"
  },
  "params": [
    {
      "name": "intensity",
      "type": "f64",
      "default": 0.8,
      "min": 0.0,
      "max": 2.0,
      "animatable": true
    },
    {
      "name": "edge_color",
      "type": "rgba",
      "default": [1.0, 0.45, 0.1, 1.0],
      "animatable": true
    }
  ],
  "textures": [
    { "binding": 1, "name": "u_tex_a", "source": "input_a", "filter": "linear", "address": "clamp" },
    { "binding": 2, "name": "u_tex_b", "source": "input_b", "filter": "linear", "address": "clamp" },
    {
      "binding": 3,
      "name": "u_noise",
      "source": "package_asset",
      "path": "assets/noise_mask.png",
      "color_mode": "data",
      "filter": "linear",
      "address": "repeat"
    }
  ],
  "uniform_buffer": {
    "binding": 0,
    "size_bytes": 64,
    "fields": [
      { "name": "u_progress",       "type": "f32",  "offset": 0,  "size": 4,  "system": true },
      { "name": "u_duration_sec",   "type": "f32",  "offset": 4,  "size": 4,  "system": true },
      { "name": "u_resolution",     "type": "vec2", "offset": 8,  "size": 8,  "system": true },
      { "name": "u_burn_threshold", "type": "f32",  "offset": 16, "size": 4 },
      { "name": "u_edge_width",     "type": "f32",  "offset": 20, "size": 4 },
      { "name": "u_glow_gain",      "type": "f32",  "offset": 24, "size": 4 },
      { "name": "u_edge_color",     "type": "vec4", "offset": 32, "size": 16 }
    ]
  }
}
```

- **数据纹理 vs 色彩纹理（`color_mode`）**：
  - `data`（噪声图、置换图、灰度遮罩）：解码后直接按原始数值上传（线性/无色域变换），避免 sRGB Gamma 扭曲数学值。
  - `working_color`（光斑、纸张纹理、叠加图）：按源色彩空间（默认 sRGB）转换到当前工作空间（`rgba16f` 线性光或 `bgra8`）后缓存。
- **内置系统 Uniform（`system: true`）**：由引擎自动注入 `u_progress`（`[0, 1]`）、`u_duration_sec`、`u_resolution`、`u_aspect` 等，脚本与草稿无需重复声明。
- **多 Pass 扩展（Phase 5 已落地）**：`manifest.json` 支持多命名 `shaders{}`（每个命名 Shader 可独立声明 `textures[]` 与 `uniform_buffer`，省略时自动回退顶层声明），配合 `source: "prev_pass"` / `"builtin"` 与 Lua 5.4 `return { passes = { ... } }`（支持 `scale ∈ [0.0625, 1.0]`、`"rt_*"` 临时 RT 乒乓与 `"builtin:black|white|transparent"` 条件短路），同时 100% 向下兼容单 Pass 写法。
- **可选外扩画布边距（`bounds_padding`）**：滤镜包（尤其是作用在 `native_size` 紧凑文字包围盒上的外发光/火焰特效，如 `text_neon_fire.yafx`）可在 `package.json` 顶层声明 `bounds_padding`（`[0, 2048]` 范围内的统一数值如 `28`，或 `{"top", "right", "bottom", "left"}` 四边对象），`tools/pack_yafx.py` 自动校验并归一化为 `manifest.json` 中的 `{"top", "right", "bottom", "left"}` 逻辑像素边距，防止光晕在紧凑字形边界处被硬裁切。

### 4.3 GLSL ↔ SPIRV-Cross ↔ Metal 跨端硬契约（防偏差必守）

为防止 Vulkan / Metal 两端出现黑屏、上下颠倒或槽位错位，所有 `.yafx` 着色器与 `tools/pack_yafx.py` 必须严格遵守以下约定：

1. **统一入口函数名**：
   - GLSL 源码写标准 `void main()`；
   - `tools/pack_yafx.py` 调用 `spirv-cross` 时**必须**加 `--rename-entry-point main frag_main frag`（避免 SPIRV-Cross 默认输出 `main0`），Metal 侧统一加载 `entry_point`（默认 `"frag_main"`），Vulkan SPIR-V 入口为 `"main"`。
2. **统一资源 Binding 映射**：
   - GLSL 中 UBO 固定 `layout(set = 0, binding = 0, std140) uniform Params { ... };`，纹理固定 `layout(set = 0, binding = 1..N) uniform sampler2D u_xxx;`；
   - `tools/pack_yafx.py` 调用 `spirv-cross` 时**必须**加 `--msl-decoration-binding`，使转译到 MSL 时保持编号一一对应：UBO 绑定到 Metal `[[buffer(0)]]`，纹理 `binding = k` 绑定到 Metal `[[texture(k)]]` **与** `[[sampler(k)]]`（注意不是从 0 重排！）。Metal 后端调用 `setFragmentTexture:atIndex:k` 与 `setFragmentSamplerState:atIndex:k`。
3. **Full-screen Triangle 顶点输入/输出与 UV 原点**：
   - 引擎内置全屏三角形顶点着色器（3 顶点，无 Vertex Buffer），向片段着色器输出唯一插值量 `layout(location = 0) in vec2 v_uv;`（MSL 对应 `[[stage_in]]` 的 `float2 v_uv [[user(locn0)]]`）；
   - **UV 原点统一为左上角 `(0, 0)`、右下角 `(1, 1)`**（与现有 Metal/Vulkan 合成器一致），Metal 与 Vulkan 采样结果完全同向，无需在片段着色器里手工翻 Y。

### 4.4 无脚本 MVP 样板包对照（`tests/data/packages/burn_wipe.yafx`）

阶段 1–3（无脚本闭环）中，`DirectUniformEvaluator` 按 `uniform_buffer.fields[].param`（省略时默认等于 `name`）直接从草稿 `params.effects[id].args` 取值打包进 UBO。无脚本版样板 GLSL 与 `manifest.json` 精确约定如下：

```glsl
// shaders/main.frag (GLSL 450, Vulkan 1.1 Core)
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0, std140) uniform Params {
  float u_progress;       // system
  float u_duration_sec;   // system
  vec2  u_resolution;     // system
  float u_intensity;      // param: "intensity"
  float u_edge_width;     // param: "edge_width"
  vec4  u_edge_color;     // param: "edge_color" (线性光 RGBA)
};

layout(set = 0, binding = 1) uniform sampler2D u_tex_a;
layout(set = 0, binding = 2) uniform sampler2D u_tex_b;
layout(set = 0, binding = 3) uniform sampler2D u_noise;

void main() {
  vec4 col_a = texture(u_tex_a, v_uv);
  vec4 col_b = texture(u_tex_b, v_uv);
  float n = texture(u_noise, v_uv).r;
  float edge = max(u_edge_width, 0.001) * sin(u_progress * 3.14159265);
  float mask = smoothstep(u_progress - edge, u_progress + edge, n);
  float glow = (1.0 - abs(mask * 2.0 - 1.0)) * u_intensity * step(0.001, edge);
  vec4 base = mix(col_b, col_a, mask);
  out_color = vec4(base.rgb + u_edge_color.rgb * glow * u_edge_color.a, max(base.a, glow * u_edge_color.a));
}
```

> 无脚本版 `manifest.json` 的 `params[]` 声明 `intensity`、`edge_width`、`edge_color`，`uniform_buffer.fields[]` 通过 `"param": "intensity"` 等显式映射到草稿参数名；进入阶段 4 挂载 Lua 后，即可精简为 4.2 节的“草稿 2 参数 → Lua 派生 4 Uniform”形态。

---

## 5. L1 参数、关键帧与 Lua 5.4 脚本沙箱

### 5.1 草稿 L1 参数表达

```json
"params": {
  "effects": {
    "tr_1": {
      "bypass": false,
      "args": {
        "intensity": {
          "type": "f64",
          "keyframes": [
            { "t": 0.0, "v": 0.2, "easing": "ease_in_out" },
            { "t": 0.5, "v": 1.2, "easing": "ease_in_out" },
            { "t": 1.0, "v": 0.0 }
          ]
        },
        "edge_color": { "type": "rgba", "value": [1.0, 0.45, 0.1, 1.0] }
      }
    }
  }
}
```

- 复用现有 [anim_track.hpp](../src/yacut/core/animation/anim_track.hpp) 的 `core::AnimValue` / `core::EvaluatedValue` / `core::ParamSchema`。
- **转场时间域**：`t ∈ [0.0, 1.0]`（归一化进度），在 L2 调整转场总时长时关键帧曲线自动等比缩放，无需修改 L1。
- **类型绑定、色彩空间与 `bypass` 语义（已定稿）**：
  - 草稿未填的参数自动回退 `manifest.params[].default`；类型不匹配时记录 warning 并回退默认值，绝不破坏 Uniform Buffer 内存布局；
  - **`color_rgba` 色彩空间转换**：草稿中的 `color_rgba` 视为 UI sRGB 颜色；打包进 UBO 时，若当前渲染工作空间为线性光（`working_color().transfer == TransferFunction::linear`，即 GPU `rgba16f`），`DirectUniformEvaluator`（及 Lua 输出的 `vec4` 颜色槽）自动对 RGB 通道执行 `srgb_to_linear`（Alpha 保持线性），防止高亮/光斑发白过曝；
  - **`bypass == true` 语义**：转场窗口内彻底关闭转场特效，直接输出**硬切**（`progress < 0.5F` 输出 A，`progress >= 0.5F` 输出 B），零自定义 Shader 开销。

### 5.2 Lua 5.4 沙箱与可选插槽策略

#### 价值评估与定位

| 能力层级 | 具体场景 | 不用脚本的痛点 |
| :--- | :--- | :--- |
| **1. 参数解耦与自适应** | 1 个用户滑块派生多个矩阵/色散/弹性分段曲线；按画布 `aspect` 横竖屏自适应 | 逻辑堆进 Fragment Shader 导致 4K 每帧重复算 830 万次 |
| **2. 动态 Multi-Pass 编排** | Kawase 模糊金字塔、条件跳过辉光 Pass、按 `progress` 分时段切 Shader | 静态 JSON 无法表达条件分支与循环迭代 |
| **3. 跨品类统一底座** | 碎片/翻页程序化几何、音频踩点（`sys.audio_energy`）、文字逐字动画 | 需在 C++ 中不断硬编码新预设 |
| **4. 云端热更新玩法** | 高频上新转场/特效包无需客户端发版（纯解释执行合规 App Store） | 每次新玩法都依赖发版 |
| **5. 六端行为一致** | macOS / iOS / Android / HarmonyOS / Windows / Linux 同字节码执行 | 多端逻辑易出现偏差 |

- **可选插槽策略（零侵入成本）**：
  - `manifest.json` 中 `"script"` 字段设为**可选**；
  - 简单单 Pass 特效包不写脚本 → 直接走 `EvaluatedValue → std140 UBO` 快速路径，**零 Lua 开销**；
  - 复杂特效包附带 `scripts/eval.lua` → 走 Lua 5.4 沙箱。
- **选型理由**：标准 **Lua 5.4**（~30 个纯 C99 文件，零第三方依赖，静态链接 ~250 KB，无 JIT 限制，全平台合规，单帧执行 ~5–30 µs）。
- **纯函数确定性契约（MVP 硬性规定）**：
  ```lua
  function eval(sys, params)
    local p = sys.progress
    local k = params.intensity
    return {
      u_burn_threshold = p,
      u_edge_width     = 0.08 * k * math.sin(p * math.pi),
      u_glow_gain      = 1.5 * k,
      u_edge_color     = params.edge_color
    }
  end
  ```
  - 严禁依赖帧间全局状态，仅由 `(sys, params)` 确定性算出结果，天然保证 **Scrub、倒放、跳帧、多线程导出** 100% 一致。
- **安全与资源隔离**：
  - 严格白名单裁剪标准库：仅开放基础库安全子集（`assert`、`error`、`ipairs`、`next`、`pairs`、`pcall`、`select`、`tonumber`、`tostring`、`type`、`xpcall`）及只读代理包装的纯函数子集 `math`（禁用 `random` / `randomseed`，避免跨包状态与 ASLR/时钟泄漏）、`string`（仅保留线性/有界函数 `byte` / `char` / `format` / `len` / `lower` / `reverse` / `sub` / `upper`，彻底禁用 `find` / `match` / `gsub` / `gmatch` 灾难回溯与 `rep` / `dump` / `pack` / `unpack`）、`table`（仅保留 `concat` / `insert` / `pack` / `remove` / `sort` / `unpack`，禁用 `move` 大跨度 C 循环 DoS）；同时在编译期排除 `liolib.c`/`loslib.c`/`loadlib.c`/`ldblib.c`/`lcorolib.c`/`linit.c`，从二进制层面隔离 `io`、`os`、`package`、`debug`、`dofile`、`loadfile`、`load`、`require`、`collectgarbage`、`raw*`、`*metatable`、`_G`，并锁死全局 string 元表防篡改；
  - `lua_sethook(L, hook, LUA_MASKCOUNT, 10000)` 防止死循环（触发后重武装为步长 1 防止 `pcall`/`xpcall` 吞错逃逸）；
  - 自定义 `lua_Alloc` 限制单 VM 内存上限（默认 2 MiB），并在 OOM 后自动全量 GC 与高水位 VM 重置；包内脚本源码大小硬限 1 MiB。
- **纯路径制与裸目录自动热重载（`FsStamp -> reload_from_path() -> SHA-256`）**：
  - Draft v1 L3 `assets{}` 严守 **100% 纯路径制**（不在草稿 JSON 中内联 GLSL / Lua / SVG 源码）：`assets.<id>.path` 既可指向打包好的 `.yafx` 归档，也可直接指向 `resource_root` 下的**开发期裸目录**（包含 `manifest.json` 或 `package.json` 及独立的 `.lua` / `.frag` / `.svg` 文件，无转义污染且享受完整 IDE 语法高亮）；
  - 编辑器宿主对路径型特效包追踪文件系统时间戳指纹 `FsStamp`：当磁盘文件变动时自动触发 `EffectPackageRegistry::reload_from_path()` 重编并比对规范化内容 **SHA-256**，仅哈希真正改变的组件会刷新 PSO 与快照，其余未变组件与解码会话 100% 复用。
- **Lua 5.4 标准宿主扩展表与内置程序化画笔（Dual-Mode Vector / Shader DSL）**：
  - 除基础安全沙箱标准库（`math` / `string` / `table` 只读子集）外，Lua 5.4 沙箱面向 `generator` / `filter` / `transition` 注入四大只读宿主表：
    1. **`svg.*`**：`svg.render(xml)`、`svg.escape(str)`、`svg.cache(key, xml)`（声明式 SVG 树 + CSS `<style>` 预展开）；
    2. **`canvas.*`（含内置程序化画笔）**：`canvas.render(fn)`（`draw_rect` / `draw_rrect` / `draw_circle` / `draw_line` / `draw_path` / `draw_text` / `draw_svg` / `with_transform` / `with_clip`）、`canvas.path(d)` + `path:pos_tan(p)`、`canvas.cache(key, w, h, fn)`，以及一等公民内置程序化画笔：
       - **`canvas.shader(sksl_code, uniforms, children)`**：基于 `SkRuntimeEffect`（SkSL）按源码 SHA-256 缓存编译 + 自动反射打包 Uniform + 支持嵌套子画笔，纹路自动跟随局部变换与笔触叠压；
       - **`canvas.noise({ kind = "fractal" | "turbulence", freq_x, freq_y, octaves, seed, tile_size })`**：基于 `SkPerlinNoiseShader` 一行生成粉笔颗粒、云雾、水墨纸纹；
       - **`canvas.linear_gradient` / `radial_gradient` / `sweep_gradient`**：支持 `> 1.0` 线性浮点 HDR 颜色节点；
    3. **`anim.*`**：`anim.timeline`、`anim.interpolate`、`anim.spring`、`anim.stagger`、`anim.ease_*` / `anim.bezier`、`anim.noise2d` / `anim.hash`（100% 纯函数确定性）；
    4. **`text.*`**：`text.measure` / `text.break_lines`（复用 HarfBuzz + `libunibreak` + `SheenBidi` 与 `SkTextBlob` 零偏差绘制）。
  - 声明式 Multi-Pass 同时支持 **`PassKind::vector_canvas`（0 纹理输入 Skia 画布）** 与 **`PassKind::custom_shader`（GLSL 全屏着色器）** 共享池化 `RGBA16F` `"rt_*"` 纹理混排，并通过 `manifest.outputs[]` + Lua `exports = { final = "input_a", mask = "rt_mask" }` 支持 1..N 多输出端口零拷贝扇出（配合 `PlanCompiler::compiled_effects_` 帧内 `EffectId -> NodeId` 记忆化，单帧严格求值 1 次）。
- **并发与实例隔离模型（多线程多实例）**：
  - **字节码全局只读共享**：预编译的 Lua bytecode 存于不可变 `EffectPackage` 中，跨 Player / Exporter / Grabber 与多特效实例零拷贝共享。
  - **`lua_State` 按执行上下文隔离（严禁跨线程共享）**：每个 `OpContext` 独立持有轻量 `LuaScriptRunner` / `lua_State` 池（空沙箱仅 ~30–60 KB）。Player / Exporter / Grabber 物理隔离、100% 无锁并发；单 `OpContext` 在 `gpu_or_render_exec()` 串行执行下仅懒创建 1 个 `lua_State`（不随 Clip 数量膨胀）。
  - **跨特效包 `_ENV` 隔离**：同一 `lua_State` 加载不同 `.yafx` 时各自绑定独立沙箱 `_ENV` 表（只读共享基础库、禁止写全局 `_G`）；每次 `eval()` 结束后清空栈（`lua_settop(L, 0)`）并按帧执行增量 GC（`lua_gc(L, LUA_GCSTEP, ...)`），防止状态串台与内存爬升。

### 5.3 声明式 Multi-Pass 脚本编排（平滑演进设计）

Lua **完全可以安全驱动 Multi-Pass 特效**，核心原则是**「声明式 Pass List（命令表）」而非直接暴露底层 GPU API**：

- 特效包可在 `manifest.json` 中声明多个命名 Shader（如 `blur_h`、`blur_v`、`combine`）；
- 单 Pass 脚本直接 `return { u_xxx = ... }`（语法糖）；Multi-Pass 脚本返回 `return { passes = { ... } }`：
  ```lua
  function eval(sys, params)
    local passes = {}
    local glow = params.glow or 0.0

    -- 条件短路：glow == 0 时跳过模糊链，零显存带宽浪费
    if glow > 0.01 then
      passes[#passes + 1] = {
        shader   = "blur_h",
        scale    = 0.5,                     -- 引擎从 texture_pool(w/2, h/2) 借临时 RT
        inputs   = { u_src = "input_a" },
        output   = "rt_ping",
        uniforms = { u_radius = glow * 4.0 }
      }
      passes[#passes + 1] = {
        shader   = "blur_v",
        scale    = 0.5,
        inputs   = { u_src = "rt_ping" },   -- 消费上一 Pass 输出
        output   = "rt_glow",
        uniforms = { u_radius = glow * 4.0 }
      }
    end

    passes[#passes + 1] = {
      shader   = "combine",
      inputs   = {
        u_tex_a = "input_a",
        u_tex_b = "input_b",
        u_noise = "pkg:noise_mask",
        u_glow  = (glow > 0.01) and "rt_glow" or "builtin:black"
      },
      output   = "final",
      uniforms = { u_glow_gain = glow }
    }
    return { passes = passes }
  end
  ```
- **安全与显存保障**：
  - 引擎硬限最大 Pass 数（如 `kMaxPassesPerEffect = 16`）与临时 RT 缩放范围（`scale ∈ [0.0625, 1.0]`）；
  - 所有 `"rt_*"` 临时纹理统一由引擎从 `IGpuContext::texture_pool()` 按 `(w*scale, h*scale, working_format)` 借用，**帧末自动归还纹理池，零泄漏、零显存碎片**；
  - 同步原语（Metal CommandEncoder 顺序 / Vulkan Image Layout Barrier）完全由引擎按 Pass 列表自动插入，脚本接触不到裸 GPU 句柄。
  - 引擎内置 `builtin:black` / `builtin:white` / `builtin:transparent` 1×1 占位纹理，方便条件短路时安全占位。

---

## 6. 引擎内部接入设计

### 6.1 核心层（`src/yacut/core/` & `src/yacut/draft/`）

1. **`DraftIdRegistry::intern_effect(std::string_view id) -> core::EffectId`**（[draft_loader.hpp](../src/yacut/draft/draft_loader.hpp)）：为每个转场/特效实例分配单调稳定整数 ID。
2. **`EffectParams`**（[effect_params.hpp](../src/yacut/core/runtime/effect_params.hpp)）：新增 `effects` 表（`EffectId → AnimatedEffectParams { bool bypass; std::vector<NamedAnimParam>; }`），随 `EffectParamsVersion` 原子快照发布。
3. **`TrackModifierSpec` 多转场表升级**（[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp)）：
   - 将现有单轨道单 `transition_mode` 升级为 `std::vector<TransitionBindingSpec> transitions`（每条绑定 `{ ClipId from_clip; ClipId to_clip; EffectId instance_id; AssetId package_asset_id; std::string mode; }`），`build_render_plan()` 按交叠的两片段 `(clip_a.id, clip_b.id)` 精确匹配，支持同一视频轨存在多个不同转场；未命中或无有效包时回退默认 `hard_cut` 硬切。
4. **`TransitionOp`**（[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp)）：扩展携带 `EffectId instance_id`、`AssetId package_asset_id`、`bool bypass`、`double duration_sec`、`std::vector<NamedEvaluatedParam> evaluated_args`（每帧 `build_render_plan()` / `CachedRenderPlanBuilder` 求值后的静态定值，保持 `RenderPlan` 纯值无锁）。

### 6.2 资源包与缓存层（新增 `src/yacut/effect/`）

- **零外部系统依赖策略（已定稿）**：
  - ZIP 归档读取采用单文件 **`miniz`**（v3.0.2，MIT / Public Domain，随仓库置于 `third_party/miniz/`，全平台零外部包依赖；`third_party/miniz/CMakeLists.txt` 以 `PUBLIC MINIZ_NO_TIME` 编译，避免并发解包 `.yafx` 时触发非线程安全的 `mktime()`/`tzset()` 调用）；
  - 内容指纹采用内置 40 行纯 C++ **SHA-256** 实现（不引入 OpenSSL）。
- **`EffectPackage`**（不可变值对象）：持有解析后的 `Manifest`、预编译 Shader 字节流、包内素材原始字节或路径、预编译 Lua bytecode、内容 `sha256`。
- **`EffectPackageRegistry`**：支持从 ZIP（`.yafx`）或裸目录加载、Schema 校验、按 `asset_id` / `package_id` / `sha256` 缓存共享。
- **`YACutEditor` 动态加载公开 API（已定稿）**：
  1. **L3 `assets{}` 路径自动加载与热重载**：草稿中 `assets["fx_burn"] = "packages/burn_wipe.yafx"` 或裸目录 `assets["bar_chart"] = "effects/bar_chart"`（含 `manifest.json` / `package.json`），在 `load()` 时自动经 `EffectPackageRegistry` 加载，并通过 **`FsStamp -> reload_from_path() -> SHA-256`** 自动检测磁盘变更增量热更；
  2. **按逻辑 ID 动态注册解耦本地路径**：`Status YACutEditor::register_effect_package(std::string package_id, std::filesystem::path local_path)`（及对应 `unregister_effect_package(package_id)`），允许 App 下载资源包落盘后直接注册，草稿只需引用逻辑 `package_id`（如 `"com.yacut.transition.burn_wipe"`）而无需绑定本机文件路径。
- **`EffectGpuCache`**（挂在 `OpContext` / `IGpuContext` 侧）：
  - 缓存已加载的 `ShaderProgramHandle`（按 `(package_sha256, shader_name, output_format)`）；
  - 懒解码并上传包内 `package_asset` 为只读 GPU 纹理（遵守 `color_mode: data | working_color`），LRU 淘汰并在 `IGpuContext` 析构前释放。

### 6.3 HAL 自定义 Shader 渲染接口（[renderer.hpp](../src/yacut/hal/renderer.hpp)）

在 `hal::IRenderer` 上仿照 `color_convert_renderer()` 增加可选能力 `custom_shader_renderer()`：

```cpp
using ShaderProgramHandle = std::uint64_t;
inline constexpr ShaderProgramHandle kInvalidShaderProgram = 0;

enum class SamplerFilter : std::uint8_t { linear = 0, nearest };
enum class SamplerAddress : std::uint8_t { clamp_to_edge = 0, repeat, mirrored_repeat };
enum class StaticTextureColorMode : std::uint8_t { data = 0, working_color };
enum class BuiltinTextureKind : std::uint8_t { black = 0, white, transparent };

struct ShaderProgramDesc {
  std::string cache_key;                          // 通常为 "<package_sha256>:<pass_name>"
  std::span<const std::byte> vulkan_spv;          // Vulkan 必填
  std::span<const std::byte> metal_lib;           // Apple 优先（匹配当前 SDK 的 .metallib）
  std::string_view metal_msl;                     // Apple 回退（离线转译的 MSL 源码）
  std::string_view entry_point = "frag_main";     // Metal 入口名（Vulkan 固定 "main"）
  std::uint32_t ubo_binding = 0;
  std::uint32_t ubo_size_bytes = 0;
  std::vector<std::uint32_t> texture_bindings;    // 用于 Vulkan 动态构建 VkDescriptorSetLayout
  PixelFormat output_format = PixelFormat::rgba16f;
};

struct StaticTextureDesc {
  std::span<const std::uint8_t> rgba8_pixels;     // 解码后的紧密 RGBA8 像素
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  StaticTextureColorMode color_mode = StaticTextureColorMode::data;
  ColorInfo target_working_color;                 // color_mode == working_color 时生效
};

struct ShaderTextureBinding {
  std::uint32_t binding = 0;
  core::FrameRef texture;                         // payload 为 hal::GpuTexture
  SamplerFilter filter = SamplerFilter::linear;
  SamplerAddress address = SamplerAddress::clamp_to_edge;
};

struct CustomShaderRequest {
  ShaderProgramHandle program = kInvalidShaderProgram;
  std::span<const ShaderTextureBinding> textures;
  std::span<const std::byte> uniform_bytes;       // 按 manifest.uniform_buffer 打包好的 std140 字节块
  TextureDescriptor output;
  ColorInfo output_color;
  std::chrono::nanoseconds pts{0};
  std::uint64_t epoch = 0;
};

class ICustomShaderRenderer {
 public:
  ICustomShaderRenderer() = default;
  ICustomShaderRenderer(const ICustomShaderRenderer&) = delete;
  ICustomShaderRenderer& operator=(const ICustomShaderRenderer&) = delete;
  virtual ~ICustomShaderRenderer() = default;
  virtual core::Expected<ShaderProgramHandle> load_program(const ShaderProgramDesc& desc) = 0;
  virtual void unload_program(ShaderProgramHandle handle) noexcept = 0;
  virtual core::Expected<core::FrameRef> upload_static_texture(const StaticTextureDesc& desc) = 0;
  virtual core::Expected<core::FrameRef> builtin_texture(BuiltinTextureKind kind) = 0;
  virtual core::Task<core::Expected<RenderResult>> render(const CustomShaderRequest& request,
                                                          const core::VideoToken& token) = 0;
};
```

- **句柄所有权与析构安全**：`ShaderProgramHandle` 为值类型单调整数 ID，底层 `MTLRenderPipelineState` / `VkPipeline` + `VkDescriptorSetLayout` 全部由 `ICustomShaderRenderer` 内部表持有，并在渲染器析构（早于 `VkDevice` / `MTLDevice` 释放）时统一清理，杜绝悬空指针或析构顺序崩溃；`IRenderer::reset_pools()` 仅清空纹理池、不销毁已编译的管线缓存。

- **多分辨率 A/B 适配**：`eval_transition()` 在进入 Custom Shader 前检查 A、B 纹理尺寸；若与 `canvas_width × canvas_height` 不一致，先用 `compositor_renderer()` 做一次等比 `fit_transform` 归一化到画布尺寸，确保 Shader 中 `uv ∈ [0, 1]` 严格对齐画布，零几何畸变。
- **色彩空间边界**：输入 A/B 均已经过 `ColorNormalizeOp` 处于统一工作空间（GPU 默认 `rgba16f` 线性光 + Premultiplied Alpha，或 `bgra8` SDR）；Shader 输出同样保持工作空间契约。
- **CPU / Mock / 无包兜底**：当 `package_asset_id == 0`、`custom_shader_renderer() == nullptr` 或包加载/执行失败时，`eval_transition()` 直接执行硬切（`hard_cut`，`progress < 0.5 ? A : B`）兜底。

---

## 7. 分阶段分步骤实施计划（先无脚本闭环，预留脚本与 Multi-Pass 扩展点）

整体采用 **「先无脚本打通 MVP 全链路 → 再插拔挂载 Lua 5.4 → 按需演进 Multi-Pass」** 的节奏：每个阶段都可独立编译、独立单测、独立验证，且从第一天起就把脚本插槽与 Multi-Pass 契约预留在接口层，避免返工。

### 阶段 1（✅ 已完成）：`.yafx` 包规范、离线打包工具与运行时加载器（无脚本）

- **Step 1.1（✅ 核心数据模型与 Schema）**：
  - 新增 `src/yacut/effect/` 目录（CMake 目标 `yacut_effect` / `yacut::effect`），定义 `EffectManifest`、`EffectParamDecl`（复用 `core::AnimValueType`）、`EffectTextureSlot`、`UniformBufferLayout`、`EffectScriptDecl`（**预留字段**：解析并保存，MVP 阶段允许为空；若非空且尚未启用脚本引擎则打 warning 走直通）；
  - 定义 `IEffectParamEvaluator` 抽象接口（输入 `(SystemUniforms, EvaluatedArgs)` → 输出 `EffectEvalPlan { std::vector<PassDispatch> }`），MVP 提供默认实现 `DirectUniformEvaluator`（直接按 `uniform_buffer.fields` 打包 `std140` 字节流，单 Pass）。
- **Step 1.2（✅ `.yafx` 动态加载器与 SPIR-V 门禁校验）**：
  - 集成单文件 `third_party/miniz/`（v3.0.2，`third_party/miniz/CMakeLists.txt` 启用 `PUBLIC MINIZ_NO_TIME` 以规避并发解包 `.yafx` 时非线程安全的 `mktime()`/`tzset()`）与内置纯 C++ SHA-256；实现 `EffectPackage`（不可变快照）与 `EffectPackageRegistry`：支持从 ZIP（`.yafx`）或裸目录动态加载、SHA-256 去重缓存、`register_package`/`unregister_package`/`reload_from_path` 逻辑 ID 注册（`YACutEditor::register_effect_package` / `unregister_effect_package` 门面已在阶段 3 接通）；
  - 落地纯 C++ SPIR-V 运行期门禁校验（Magic `0x07230203`、Version ∈ `[1.0, 1.3]`、`OpCapability` 白名单 `{Matrix, Shader, Sampled1D, Image1D}`、零 `OpExtension`、UBO ≤ 16 KB / 纹理槽 ≤ 8 校验）。
- **Step 1.3（✅ 离线打包脚本 + 样板转场包）**：
  - 编写 `tools/pack_yafx.py`：调用 `glslangValidator -V --target-env vulkan1.1 --target-env spirv1.3` → `spirv-val --target-env vulkan1.1` → `spirv-cross --msl --msl-version 20300 --msl-decoration-binding --rename-entry-point main frag_main frag` + `--reflect` → 可选 `xcrun metal/metallib`（macOS/iOS），自动生成 `uniform_buffer` 偏移表并打包确定性 `.yafx`；
  - 制作无脚本样板转场包 `tests/data/packages/burn_wipe.yafx`（2 路视频输入 + 1 张 `noise_mask.png` 数据纹理 + `intensity`/`edge_color`/`edge_width` 参数）。
- **验收状态**：`yacut_unit_tests effect_package`（含 ASan/UBSan、TSan）全通，`build/preview` 全量 `ctest` + 压测套件通过，`DirectUniformEvaluator` 打包微基准纳入 `yacut_benchmark`。

---

### 阶段 2（✅ 已完成）：HAL `ICustomShaderRenderer` 与 GPU 纹理/管线缓存

- **Step 2.1（✅ HAL 接口与内置占位纹理）**：
  - 在 [renderer.hpp](../src/yacut/hal/renderer.hpp) 新增 `ShaderProgramHandle`、`SamplerFilter`、`SamplerAddress`、`StaticTextureColorMode`、`BuiltinTextureKind`、`ShaderProgramDesc`、`StaticTextureDesc`、`ShaderTextureBinding`、`CustomShaderRequest`、`hal::ICustomShaderRenderer`（`load_program`、`unload_program`、`upload_static_texture`、`builtin_texture`、`render`）及 `IRenderer::custom_shader_renderer()`（CPU/Mock 返回 `nullptr`）。
- **Step 2.2（✅ Metal 后端实现）**：
  - 在 `src/yacut/platform/apple/` 新增共享 `metal_texture_storage.hpp` 与 `metal_custom_shader_renderer.mm`：优先加载 `.metallib`，无匹配目标时回退加载离线转译的 `metal_msl` 并原子落盘 `MTLBinaryArchive` 缓存；内置 Full-screen Triangle 顶点着色器；强制 1:1 槽位/UBO 16 KB 上限校验与动态 `binding` 纹理 + 缓存 Sampler 状态 + `setFragmentBytes:`/`MTLBuffer` 提交。
- **Step 2.3（✅ Vulkan 后端实现）**：
  - 在 `src/yacut/platform/vulkan/` 新增 `shaders/custom_fullscreen.vert` 与 `vulkan_custom_shader_renderer.cpp`：按 `manifest` 动态构建 `VkDescriptorSetLayout`（UBO binding 0 + N 个 `COMBINED_IMAGE_SAMPLER`）与共享工厂创建的 `VkPipeline`（清屏为 `(0,0,0,0)` 与 Metal 对齐）；从可重置 `CommandSlot::desc_pool` 分配描述符集提交全屏三角形绘制；同步将 [src/yacut/platform/vulkan/CMakeLists.txt](../src/yacut/platform/vulkan/CMakeLists.txt) 着色器编译锁定 `--target-env vulkan1.1 --target-env spirv1.3` 并全量通过 `spirv-val --target-env vulkan1.1`。
- **Step 2.4（✅ `EffectGpuCache` 与 `OpContext` 集成）**：
  - 新增 `src/yacut/editor/effect_gpu_cache.{hpp,cpp}` 并接入 `OpContext::effect_packages` 与 `OpContext::effect_gpu_cache()`：按 `(package_sha256, shader_name, output_format)` 缓存 `ShaderProgramHandle`（兼容 Phase 5 多 Pass 与 iOS Simulator MSL 回退），按有界 LRU 懒解码上传包内素材（严格区分 `data` 与 `working_color`），在 `OpContext::shutdown()` 中早于渲染器安全卸载释放。
- **验收状态**：`build/preview` 全量 `ctest`（`yacut_unit_tests` 含 `metal_custom_shader` / `effect_gpu_cache` + `yacut_engine_smoke_tests`）及 `build/asan` 全通；`build/bench` 实测 `metal_custom_shader_burn_wipe_1080p`（Apple M1 Max, 1080p `rgba16f`）Median `0.29 ms`（~3485 fps）。

---

### 阶段 3（✅ 已完成）：草稿 L2/L1 模型、`Timeline` 展开与 `RenderPlan` 接通

- **Step 3.1（✅ L2 `DraftTransition` 解析与编译展开）**：
  - 在 [draft_model.hpp](../src/yacut/draft/draft_model.hpp) 新增 `TransitionLayout`、`DraftTransition`（`id`, `from_clip`, `to_clip`, `asset_id`, `duration_ms`, `alignment`, `layout: handle|ripple`, `overflow: freeze_edge|transparent|loop`）与 `DraftTrack::transitions` + `normalize_transitions()`；
  - 在 `compile_draft()` 实现严谨的 `duration + alignment` 展开逻辑（推导 `pre`/`post`、按有符号速率外推源时刻、相邻边界与比例三路交叠裁剪、`overflow_policy` 透传、伴随音频同窗同步与交叉淡化底线），同时支持 L3 路径型外部 `.yafx` 资源包与逻辑 `package_id` 注册绑定（未绑定有效包时回退 `hard_cut` 硬切兜底）。
- **Step 3.2（✅ L1 `params.effects[id]` 与 `DraftIdRegistry::intern_effect`）**：
  - 补全 `DraftIdRegistry::intern_effect()` / `find_effect()`；
  - 在 `DraftParams`（`DraftEffectParams`）与 [effect_params.hpp](../src/yacut/core/runtime/effect_params.hpp)（`NamedAnimParam` / `AnimatedEffectParams` / `NamedEvaluatedParam` / `EvaluatedEffectParams` / `set_effect` / `find_effect` / `eval_effect`）新增 `effects` 表，支持 `bypass` 与全部 9 种 `AnimValueType`（显式 `"type"` 标签与裸字面量推断、关键帧曲线与 RFC 7396 Patch），走 `EffectParamsVersion` 原子快照零 rebuild 热更并保活伴随音频交叉淡化底线。
- **Step 3.3（✅ `RenderPlan`、`TransitionOp` 与 `YACutEditor` 全链路闭环）**：
  - 在 [render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp) 扩展 `ClipDecodeOp::overflow_policy`、`TransitionBindingSpec`、`TrackModifierSpec::transitions`、`TransitionOp`（`instance_id`、`package_asset_id`、`bypass`、`duration_sec`、`evaluated_args`）并升级 `CachedRenderPlanBuilder` 原地刷新；
  - 在 [clip_decode_op.cpp](../src/yacut/editor/ops/clip_decode_op.cpp) 与 [render_node_evaluator.cpp](../src/yacut/editor/render_node_evaluator.cpp) 落地共享确定性 `overflow_policy` 采样夹紧/循环；在 [transition_op.cpp](../src/yacut/editor/ops/transition_op.cpp) 落地 `bypass` 硬切、A/B 多分辨率画布 `fit_transform` 归一化、`IEffectParamEvaluator` UBO 打包与多 Pass `"rt_*"` 循环提交 `custom_shader_renderer()`（CPU/Mock、无有效包或失败时直接执行 `hard_cut` 硬切兜底）；
  - 在 `YACutEditor` 接通 `register_effect_package()` / `unregister_effect_package()`、共享 `EffectPackageRegistry`（跨 Player / Exporter / Grabber 与 `clone()`）及 preview 样板草稿 `tests/data/drafts/17-preview-yafx-burn-wipe-720p.json`。
- **验收状态**：
  - `build/preview` 全量 `ctest`（`yacut_unit_tests` 含 `RenderPlan` / `EffectParams` / `DraftTransition` / `TransitionYafxE2E` + `yacut_engine_smoke_tests`）及 `build/asan` / `build/tsan`（零项目代码竞态）全通；
  - `build/bench` 实测 `metal_custom_shader_burn_wipe_1080p` Median `0.294 ms`（`3401 fps`）、`effect_direct_uniform_eval_100k` Median `14.49 ms`（`6.90M frames/s`）；
  - `yacut_macos_preview tests/data/drafts/17-preview-yafx-burn-wipe-720p.json` 实跑验证 Metal 零回读 `CAMetalLayer` 稳定 30fps、`[render.transition]` p50 `0.251 ms`。

---

### 阶段 4（✅ 已完成）：挂载 Lua 5.4 纯函数沙箱

> 得益于阶段 1 预留的 `IEffectParamEvaluator` 接口，本阶段**不改动 HAL、不改动草稿模型、不改动 `RenderPlan`**，属于纯增量插件式接入。

- **Step 4.1（✅ 静态集成标准 Lua 5.4.7）**：
  - 在 `third_party/lua54/` 静态集成官方标准 **Lua 5.4.7**（MIT，纯 C99，独立目标 `yacut_lua54`，以 `-w`/`/W0` 隔离告警、`PRIVATE` 链接入 `yacut_effect`；编译期排除 `lua.c`/`luac.c`/`onelua.c` 及 `liolib.c`/`loslib.c`/`loadlib.c`/`ldblib.c`/`lcorolib.c`/`lutf8lib.c`/`linit.c` 兼顾沙箱纵深防御与 iOS 兼容）。
- **Step 4.2（✅ `LuaEffectParamEvaluator` 沙箱与共享打包 SSOT）**：
  - 新增 `src/yacut/effect/lua_effect_evaluator.{hpp,cpp}` 并接入 `OpContext::effect_evaluator` 默认实现；抽取 `src/yacut/effect/uniform_packing_internal.hpp` 与 `kMaxPassesPerEffect` 与 `DirectUniformEvaluator` / `TransitionOp` 共享 std140 打包与 `UniformColorSpace`（`"srgb"` / `"linear"` / 关联 `color_rgba` 自动推断）单一事实源；
  - 无脚本包零开销直通 `DirectUniformEvaluator`（不创建 `lua_State`、无锁）；有脚本包按 `sha256` 缓存已编译 chunk、每帧注入全新隔离 `_ENV` + 冻结只读白名单标准库（拦截 `math.random`/`randomseed`、`string.find`/`match`/`gsub`/`gmatch`/`rep`/`dump`、`table.move`、`pcall`/`xpcall` 死循环与 2 MiB 内存炸弹）+ 帧末清栈与增量 GC，并预留 `return { passes = { ... } }` 解析入口。
- **Step 4.3（✅ Lua 样板包与端到端实测闭环）**：
  - 新增 Lua 脚本化样板转场包 `tests/data/packages/burn_wipe_lua.yafx`（源码位于 `tests/data/packages/burn_wipe_lua_src/`：草稿仅传 2 参数 `intensity` + `edge_color`，由 `scripts/eval.lua` 派生 4 个 Shader uniform：`u_burn_threshold` / `u_edge_width` / `u_glow_gain` / `u_edge_color`）及预览草稿 `tests/data/drafts/18-preview-yafx-lua-burn-wipe-720p.json`；
- **验收状态**：
  - `build/preview` 全量 `ctest`（含 `lua_effect_evaluator` 8 项安全/并发单测 + `TransitionYafxE2E` 8 项含 Draft 18 GPU 渲染/L1 零 rebuild 热更/正倒序 Scrub 像素一致性 + `yacut_engine_smoke_tests`）、`build/asan`（零内存/UB 异常）与 `build/tsan`（8 线程并发零竞态）全通；
  - `build/bench`（Apple M1 Max, Release）实测 `effect_lua_uniform_eval_100k` Median `~193 ms`（**`~1.93 µs/frame`**，`~518k frames/s`）、`effect_direct_uniform_eval_100k` Median `~14.5 ms`（`~6.90M frames/s`）；
  - `yacut_macos_preview tests/data/drafts/18-preview-yafx-lua-burn-wipe-720p.json` 实跑验证 Metal 零回读 `CAMetalLayer` 稳定 30fps、`[render.transition]` 稳态 `p50 ≈ 0.318 ms`。

---

### 阶段 5（✅ 已完成）：声明式 Multi-Pass 脚本编排

- **Step 5.1（✅ 多着色器离线打包与 `EffectManifest` 每 Shader 布局 SSOT）**：
  - 升级 `tools/pack_yafx.py`：支持多命名 `shaders{}` 独立编译与反射、16 字节 std140 / Metal 结构体尾部对齐填充（如 `blur_v` 28 → 32 B 对齐 MSL `sizeof(Params)`）、`source: "builtin"` / `"clamp_to_edge"` 校验、重复纹理名与 Shader stem 拦截，以及当 `entry_shader` 指向 `shaders{}` 中某命名项时自动镜像顶层 `textures` / `uniform_buffer`（验证 `burn_wipe.yafx` 与 `burn_wipe_lua.yafx` 字节级确定性不变）；
  - 扩展 `EffectShaderEntry` 支持可选独立 `textures` 与 `uniform_buffer`，并在 `EffectManifest` 提供 `find_shader()` / `shader_uniform_buffer()` / `shader_textures()` 单一事实源查询（省略时回退顶层布局），逐 Shader 校验绑定冲突、UBO ≤ 16 KB 与纹理槽 ≤ 8；`assemble_package()` 逐 Shader 校验 SPIR-V 并加载/SHA-256 哈希所有 per-shader `package_asset`。
- **Step 5.2（✅ 严格 Lua Multi-Pass 校验与每 Pass 分辨率缩放）**：
  - 在 `LuaEffectParamEvaluator` 中强化 `return { passes = { ... } }` 校验：`1 <= passes.size() <= 16`、Shader 名存在性、`scale` 有限且属于 `[0.0625, 1.0]`（默认 `1.0`，末 Pass 归一化为 `1.0`）、非末 Pass 输出必须为 `"rt_<name>"`、末 Pass 输出严格为 `"final"`、`inputs` 仅允许 `"input_a"` / `"input_b"` / `"pkg:<rel_path_or_slot>"` / `"builtin:black|white|transparent"` 或已产出的 `"rt_<name>"`（严格拦截未写先读）；
  - 按 `pass_w = max(1u, lround(sys.width * scale))`、`pass_h = max(1u, lround(sys.height * scale))` 计算每 Pass 分辨率，使用该 Pass 专属 `shader_uniform_buffer(pass.shader_name)` 打包 UBO 并注入对应 Pass 的 `u_resolution` / `u_aspect`。
- **Step 5.3（✅ `EffectGpuCache` / `TransitionOp` 乒乓执行、`glow_burn_wipe.yafx` 与 Draft 19）**：
  - `EffectGpuCache::get_or_load_program()` 按 `(package_sha256, shader_name, output_format)` 绑定每个命名 Shader 自身的 UBO 与纹理槽；`TransitionOp` 支持跨 Shader/顶层 `pkg:` 槽位确定性解析（遵守 `color_mode`）、`"rt_*"` 临时 RT 借用与早释放（消费结束后立即归还 `texture_pool()`）以及 `builtin:*` 条件短路；
  - 新增多 Pass 样板转场包 `tests/data/packages/glow_burn_wipe.yafx`（源码位于 `tests/data/packages/glow_burn_wipe_src/`，15 文件、103,006 B、确定性 SHA-256 `5165de73...`，含 `glow_extract_h` / `blur_v` / `combine` 3 个预编译 Shader；`glow <= 0.01` 自动 1-Pass 短路，`glow > 0.01` 按 `blur_passes = 1..4` 动态编排 3/5/7/9 Pass 半/四分之一分辨率高斯光晕乒乓链）与预览草稿 `tests/data/drafts/19-preview-yafx-multipass-glow-720p.json`。
- **验收状态**：
  - `build/preview` 全量 `ctest` 100% 通过（2/2：`yacut_unit_tests` 含 `effect_package` 8/8、`effect_gpu_cache` 5/5、`lua_effect_evaluator` 10/10 覆盖 1-Pass 短路/5-Pass 乒乓与全部异常拦截、`TransitionYafxE2E` 9/9 覆盖 Draft 19 5-Pass & 7-Pass GPU 渲染、L1 零 rebuild `glow=0.0` 短路、正倒序 Scrub 像素一致性与 20 帧池复用 + `yacut_engine_smoke_tests`）；
  - `build/asan` 32/32 通过（零 ASan/UBSan 异常）；`build/tsan` 全通（`lua_effect_evaluator` 10/10 含 8 线程压测、`effect_package` 8/8、`effect_gpu_cache` 5/5、`TransitionYafxE2E` 9/9 零项目代码竞态）；
  - `build/bench`（Apple M1 Max, Release, 1080p `rgba16f`）：`effect_direct_uniform_eval_100k` Median `16.35 ms`（`~0.16 µs/frame`）、`effect_lua_uniform_eval_100k` Median `192.75 ms`（`~1.93 µs/frame`）、`metal_custom_shader_burn_wipe_1080p` Median `0.267–0.286 ms`（`3491–3748 fps`）、`metal_custom_shader_multipass_glow_1080p`（5 Pass）Median `0.458–0.523 ms`（`1910–2184 fps`，End GPU Alloc `0.7 MB`）；
  - `yacut_macos_preview tests/data/drafts/19-preview-yafx-multipass-glow-720p.json` 实跑验证 Metal 零回读 `CAMetalLayer` 稳定 30fps（`render.present present p50 ≈ 0.07–0.08 ms`），5-Pass `tr_glow_burn` 稳态 `[render.transition] p50 = 0.330 ms`，7-Pass `tr_glow_burn_2` 稳态 `p50 = 0.295–0.319 ms`，视觉逐帧抽检通过。
