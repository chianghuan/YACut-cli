# YACut 转场与特效资源包（`.fxpkg`）MVP 架构设计

> **状态**：设计评审中（Design Draft）  
> **日期**：2026-12-18  
> **关联文档**：[draft_v2_design.md](draft_v2_design.md) · [draft_implementation_plan.md](draft_implementation_plan.md) · [render_plan.md](render_plan.md) · [color_management.md](color_management.md)

---

## 1. MVP 目标与核心需求

以一个**特定交叠转场特效包**（例如「噪声燃烧/光斑擦除转场 `burn_wipe.fxpkg`」：2 路视频输入 + 1 张包内噪声图 + 1 段 Lua 转换脚本）为 MVP，搭建 YACut 动态特效/转场的基础设施，满足以下 9 项核心约束：

1. **可下载、可动态加载**：标准单文件归档（`.fxpkg`），支持远程下载落盘后热注册使用，开发期支持裸目录直读。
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
        PKG[".fxpkg 资源包<br/>manifest + shaders + assets + lua"]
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
  - **向下兼容**：若草稿未写 `transitions[]` 但同轨两片段已物理交叠，仍保持现有隐式默认 `cross_dissolve`。
- **运行时 `Timeline`（面向渲染/音频管线）保持「物理交叠」**：
  - `compile_draft()` 将声明式转场确定性展开为 `Timeline` 中的物理交叠 `Clip` 与 `TransitionSpec`；
  - 下游 `Timeline::query()`、音频交叉淡化、Scrub、预热、导出全部复用既有成熟机制，零架构破坏。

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

引擎运行时 C++ 侧（[vulkan_gpu_context.cpp](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp)）保持**向下兼容 Vulkan 1.1/1.0、设备支持 1.2 时自动开启可选 `timelineSemaphore`**；而 **Shader 产物与 `.fxpkg` 资源包** 通过以下四道硬门禁强制锁死在全端通用子集内：

1. **编译期目标版本锁定**（CMake 与 `.fxpkg` 打包脚本）：
   - Vulkan：`glslangValidator -V --target-env vulkan1.1 --target-env spirv1.3`（需兼容最老 Vulkan 1.0 设备时可收紧为 `--target-env vulkan1.0`）。
   - Metal：`spirv-cross --msl --msl-version 20300`（MSL 2.3，覆盖 iOS 14+ / macOS 11+）；离线编译 `.metallib` 时显式指定 `-std=macos-metal2.3 -mmacosx-version-min=11.0` 与 `-std=ios-metal2.3 -mios-version-min=14.0`。
2. **打包期静态校验与能力白名单**：
   - 运行 `spirv-val --target-env vulkan1.1 main.spv` 做严格规范校验；
   - 扫描 SPIR-V 的 `OpCapability` / `OpExtension`：仅允许基础 `Shader`（及基础采样）能力，**禁止** `Float64`、`Int64`、`Geometry`、`Tessellation`、`Bindless / RuntimeDescriptorArray`、`Subgroup*` 等非全端通用扩展；
   - 校验资源配额：单 Pass UBO ≤ 16 KB、纹理绑定数 ≤ 8（留足移动端 `maxPerStageDescriptorSampledImages` 最低保底 16 的安全余量）。
3. **端侧加载期运行时校验（防非法第三方包）**：
   - `EffectPackageRegistry` 加载外部 `.fxpkg` 时，用纯 C++ 解析 `.spv` 头部（Magic `0x07230203`、Version ≤ `0x00010300`）并扫一遍 `OpCapability` (opcode 17) / `OpExtension` (opcode 10) 白名单；不合规则返回 `unsupported_format` 并优雅降级为内置 `cross_dissolve`，防止劣质包触发移动端驱动崩溃。
4. **CI 自动化验证**：
   - CI 启用 `VK_LAYER_KHRONOS_validation` 配合软光栅 Vulkan 驱动（Lavapipe / SwiftShader）执行测试，自动拦截越界版本特性与描述符绑定错误。

---

## 4. `.fxpkg` 资源包规范

### 4.1 目录结构

```text
burn_wipe.fxpkg (ZIP 归档，开发期允许裸目录)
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
- **预留多 Pass 扩展**：MVP 为单 Pass Fragment Shader；后续可在 `manifest.json` 升级为 `passes[]` 数组并引入 `source: "prev_pass"`，兼容单 Pass 写法。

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

- 复用现有 [anim_track.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/core/animation/anim_track.hpp) 的 `core::AnimValue` / `core::EvaluatedValue` / `core::ParamSchema`。
- **转场时间域**：`t ∈ [0.0, 1.0]`（归一化进度），在 L2 调整转场总时长时关键帧曲线自动等比缩放，无需修改 L1。
- **类型绑定与容错**：草稿未填的参数自动回退 `manifest.params[].default`；类型不匹配时记录 warning 并回退默认值，绝不破坏 Uniform Buffer 内存布局。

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
  - 仅开放 `math`、`string`、`table` 与基础库，禁用 `io`、`os`、`package`、`debug`、`dofile`、`loadfile`；
  - `lua_sethook(L, hook, LUA_MASKCOUNT, 10000)` 防止死循环；
  - 自定义 `lua_Alloc` 限制单 VM 内存上限（如 2 MB）。
- **并发与实例隔离模型（多线程多实例）**：
  - **字节码全局只读共享**：预编译的 Lua bytecode 存于不可变 `EffectPackage` 中，跨 Player / Exporter / Grabber 与多特效实例零拷贝共享。
  - **`lua_State` 按执行上下文隔离（严禁跨线程共享）**：每个 `OpContext` 独立持有轻量 `LuaScriptRunner` / `lua_State` 池（空沙箱仅 ~30–60 KB）。Player / Exporter / Grabber 物理隔离、100% 无锁并发；单 `OpContext` 在 `gpu_or_render_exec()` 串行执行下仅懒创建 1 个 `lua_State`（不随 Clip 数量膨胀）。
  - **跨特效包 `_ENV` 隔离**：同一 `lua_State` 加载不同 `.fxpkg` 时各自绑定独立沙箱 `_ENV` 表（只读共享基础库、禁止写全局 `_G`）；每次 `eval()` 结束后清空栈（`lua_settop(L, 0)`）并按帧执行增量 GC（`lua_gc(L, LUA_GCSTEP, ...)`），防止状态串台与内存爬升。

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

1. **`DraftIdRegistry::intern_effect(std::string_view id) -> core::EffectId`**（[draft_loader.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/draft/draft_loader.hpp)）：为每个转场/特效实例分配单调稳定整数 ID。
2. **`EffectParams`**（[effect_params.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/core/runtime/effect_params.hpp)）：新增 `effects` 表（`EffectId → AnimatedEffectParams { bool bypass; std::vector<NamedAnimParam>; }`），随 `EffectParamsVersion` 原子快照发布。
3. **`TransitionOp`**（[render_plan.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/core/runtime/render_plan.hpp)）：扩展携带 `EffectId instance_id`、`AssetId package_asset_id`、`bool bypass`、`double duration_sec`、`std::vector<NamedEvaluatedParam> evaluated_args`（每帧 `build_render_plan()` / `CachedRenderPlanBuilder` 求值后的静态定值，保持 `RenderPlan` 纯值无锁）。

### 6.2 资源包与缓存层（新增 `src/yacut/effect/`）

- **`EffectPackage`**（不可变值对象）：持有解析后的 `Manifest`、预编译 Shader 字节流、包内素材原始字节或路径、预编译 Lua bytecode、内容 `sha256`。
- **`EffectPackageRegistry`**：支持从 ZIP（`.fxpkg`）或裸目录加载、Schema 校验、按 `asset_id` / `sha256` 缓存共享。
- **`EffectGpuCache`**（挂在 `OpContext` / `IGpuContext` 侧）：
  - 缓存已加载的 `ShaderProgramHandle`（按 `package_hash + output_format`）；
  - 懒解码并上传包内 `package_asset` 为只读 GPU 纹理（遵守 `color_mode: data | working_color`），LRU 淘汰并在 `IGpuContext` 析构前释放。

### 6.3 HAL 自定义 Shader 渲染接口（[renderer.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/hal/renderer.hpp)）

在 `hal::IRenderer` 上仿照 `color_convert_renderer()` 增加可选能力 `custom_shader_renderer()`：

```cpp
enum class SamplerFilter : std::uint8_t { linear = 0, nearest };
enum class SamplerAddress : std::uint8_t { clamp_to_edge = 0, repeat, mirrored_repeat };

struct ShaderTextureBinding {
  std::uint32_t binding = 0;
  core::FrameRef texture;      // payload 为 hal::GpuTexture
  SamplerFilter filter = SamplerFilter::linear;
  SamplerAddress address = SamplerAddress::clamp_to_edge;
};

struct CustomShaderRequest {
  ShaderProgramHandle program;
  std::span<const ShaderTextureBinding> textures;
  std::span<const std::byte> uniform_bytes;   // 按 manifest.uniform_buffer 打包好的 std140 字节块
  TextureDescriptor output;
  ColorInfo output_color;
  std::chrono::nanoseconds pts{0};
  std::uint64_t epoch = 0;
};

class ICustomShaderRenderer {
 public:
  virtual ~ICustomShaderRenderer() = default;
  virtual core::Expected<ShaderProgramHandle> load_program(const ShaderProgramDesc& desc) = 0;
  virtual core::Expected<core::FrameRef> upload_static_texture(const StaticTextureDesc& desc) = 0;
  virtual core::Task<core::Expected<RenderResult>> render(const CustomShaderRequest& request,
                                                          const core::VideoToken& token) = 0;
};
```

- **多分辨率 A/B 适配**：`eval_transition()` 在进入 Custom Shader 前检查 A、B 纹理尺寸；若与 `canvas_width × canvas_height` 不一致，先用 `compositor_renderer()` 做一次等比 `fit_transform` 归一化到画布尺寸，确保 Shader 中 `uv ∈ [0, 1]` 严格对齐画布，零几何畸变。
- **色彩空间边界**：输入 A/B 均已经过 `ColorNormalizeOp` 处于统一工作空间（GPU 默认 `rgba16f` 线性光 + Premultiplied Alpha，或 `bgra8` SDR）；Shader 输出同样保持工作空间契约。
- **CPU / Mock 降级**：当 `custom_shader_renderer() == nullptr` 时，`eval_transition()` 优雅降级为内置 `cross_dissolve` 并记录 warning。

---

## 7. 分阶段分步骤实施计划（先无脚本闭环，预留脚本与 Multi-Pass 扩展点）

整体采用 **「先无脚本打通 MVP 全链路 → 再插拔挂载 Lua 5.4 → 按需演进 Multi-Pass」** 的节奏：每个阶段都可独立编译、独立单测、独立验证，且从第一天起就把脚本插槽与 Multi-Pass 契约预留在接口层，避免返工。

### 阶段 1：`.fxpkg` 包规范、离线打包工具与运行时加载器（无脚本）

- **Step 1.1（核心数据模型与 Schema）**：
  - 新增 `src/yacut/effect/` 目录，定义 `EffectManifest`、`EffectParamDecl`（复用 `core::AnimValueType`）、`EffectTextureSlot`、`UniformBufferLayout`、`EffectScriptDecl`（**预留字段**：解析并保存，MVP 阶段允许为空；若非空且尚未启用脚本引擎则打 warning 走直通）；
  - 定义 `IEffectParamEvaluator` 抽象接口（输入 `(SystemUniforms, EvaluatedArgs)` → 输出 `EffectEvalPlan { std::vector<PassDispatch> }`），MVP 提供默认实现 `DirectUniformEvaluator`（直接按 `uniform_buffer.fields` 打包 `std140` 字节流，单 Pass）。
- **Step 1.2（`.fxpkg` 动态加载器与 SPIR-V 门禁校验）**：
  - 实现 `EffectPackage`（不可变快照）与 `EffectPackageRegistry`：支持从 ZIP（`.fxpkg`，轻量 miniz/libzip）或裸目录动态加载、SHA-256 缓存、热注册；
  - 落地 50 行纯 C++ SPIR-V 运行期门禁校验（Magic `0x07230203`、Version ≤ `1.3`、`OpCapability` / `OpExtension` 白名单、UBO/纹理槽上限校验）。
- **Step 1.3（离线打包脚本 + 样板转场包）**：
  - 编写 `tools/pack_fxpkg.py`：调用 `glslangValidator -V --target-env vulkan1.1` → `spirv-val` → `spirv-cross --msl --msl-version 20300 --reflect` → 可选 `xcrun metal/metallib`（macOS/iOS），自动生成 `uniform_buffer` 偏移表并打包 `.fxpkg`；
  - 制作无脚本样板转场包 `tests/data/packages/burn_wipe.fxpkg`（2 路视频输入 + 1 张 `noise_mask.png` 数据纹理 + `intensity`/`edge_color`/`edge_width` 参数）。
- **验收标准**：单元测试验证裸目录 & ZIP 双形态加载、非法 SPIR-V Capability 拦截、UBO `std140` 打包字节布局精确匹配反射偏移。

---

### 阶段 2：HAL `ICustomShaderRenderer` 与 GPU 纹理/管线缓存

- **Step 2.1（HAL 接口与内置占位纹理）**：
  - 在 [renderer.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/hal/renderer.hpp) 新增 `hal::ICustomShaderRenderer`（`load_program`、`upload_static_texture`、`render`）及 `IRenderer::custom_shader_renderer()`（CPU/Mock 返回 `nullptr`）。
- **Step 2.2（Metal 后端实现）**：
  - 在 `src/yacut/platform/apple/` 实现 `MetalCustomShaderRenderer`：优先加载 `.metallib`，无匹配目标时回退加载离线转译的 `metal_msl` 并落盘 `MTLBinaryArchive` 缓存；内置 Full-screen Triangle 顶点着色器；支持动态 `binding` 纹理 + Sampler 状态 + `setFragmentBytes:`。
- **Step 2.3（Vulkan 后端实现）**：
  - 在 `src/yacut/platform/vulkan/` 实现 `VulkanCustomShaderRenderer`：按 `manifest` 动态构建 `VkDescriptorSetLayout`（UBO binding 0 + N 个 `COMBINED_IMAGE_SAMPLER`）与 `VkPipeline`；从环形 `VkDescriptorPool` 分配描述符集提交全屏三角形绘制；同步将现有 [src/yacut/platform/vulkan/CMakeLists.txt](file:///Users/guangnian/extra/YACut-cli/src/yacut/platform/vulkan/CMakeLists.txt) 的着色器编译参数显式锁定 `--target-env vulkan1.1`。
- **Step 2.4（`EffectGpuCache`）**：
  - 在 `OpContext` 侧新增 `EffectGpuCache`：按 `(package_hash, output_format)` 缓存 `ShaderProgramHandle`，按 `(package_hash, asset_rel_path)` 懒解码并上传包内素材（严格区分 `color_mode: data` 与 `working_color`），在 `IGpuContext` 销毁前安全释放。
- **验收标准**：离屏渲染单测加载 `burn_wipe.fxpkg` 对 A/B 纯色/渐变纹理在 `progress = 0.0 / 0.5 / 1.0` 做像素断言（Metal 实测 + Vulkan 编译/Validation Layers 通过）。

---

### 阶段 3：草稿 L2/L1 模型、`Timeline` 展开与 `RenderPlan` 接通

- **Step 3.1（L2 `DraftTransition` 解析与编译展开）**：
  - 在 [draft_model.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/draft/draft_model.hpp) 新增 `DraftTransition`（`id`, `from_clip`, `to_clip`, `asset_id`, `duration_ms`, `alignment`, `layout: handle|ripple`, `overflow: freeze_edge|transparent|loop`）与 `DraftTrack::transitions`；
  - 在 `compile_draft()` 实现严谨的 `duration + alignment` 展开逻辑（推导 `pre`/`post`、按有符号速率外推源时刻、相邻边界与三路交叠校验、`overflow` 标记传递），并向下兼容无 `transitions[]` 的隐式 `cross_dissolve`。
- **Step 3.2（L1 `params.effects[id]` 与 `DraftIdRegistry::intern_effect`）**：
  - 补全 `DraftIdRegistry::intern_effect()`；
  - 在 `DraftParams` 与 [effect_params.hpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/core/runtime/effect_params.hpp) 新增 `effects` 表，支持 `bypass` 与带显式 `"type"` 标签的任意 `AnimValue` 关键帧曲线（归一化进度 `t ∈ [0.0, 1.0]`），走 `EffectParamsVersion` 原子快照热更。
- **Step 3.3（`RenderPlan` 与 `TransitionOp` 闭环）**：
  - 扩展 `TransitionOp` 携带 `instance_id`、`package_asset_id`、`bypass`、`duration_sec`、`evaluated_args`（并更新 `CachedRenderPlanBuilder` 原地刷新逻辑）；
  - 升级 [transition_op.cpp](file:///Users/guangnian/extra/YACut-cli/src/yacut/editor/ops/transition_op.cpp)：支持 `overflow` 越界处理、A/B 多分辨率画布 `fit_transform` 归一化、调用 `IEffectParamEvaluator` 打包 UBO 并提交 `custom_shader_renderer()`；CPU/Mock 或加载失败时优雅降级为 `cross_dissolve`。
- **验收标准**：
  - 单元测试覆盖 `handle`/`ripple` 展开、`alignment = 0.0 / 0.5 / 1.0`、`overflow = freeze_edge` 超长转场、L2 改时长触发重建、L1 改参数/关键帧零 rebuild；
  - 新增 1 份 preview 测试草稿在 `yacut_macos_preview` 实跑验证（含播放态 L1 实时调参、暂停态即时刷静帧、Scrub 与导出一致）。

---

### 阶段 4（后续扩展）：挂载 Lua 5.4 纯函数沙箱

> 得益于阶段 1 预留的 `IEffectParamEvaluator` 接口，本阶段**不改动 HAL、不改动草稿模型、不改动 `RenderPlan`**，属于纯增量插件式接入。

- **Step 4.1**：通过 `third_party/lua54`（或 FetchContent）静态集成标准 Lua 5.4（~30 个 C99 文件，无外部依赖）。
- **Step 4.2**：实现 `LuaEffectParamEvaluator`（挂在 `OpContext` 侧，多线程多 `lua_State` 隔离 + 跨包 `_ENV` 沙箱 + `LUA_MASKCOUNT` 步数限制 + 自定义 `lua_Alloc` 2MB 上限 + 增量 GC）。
- **Step 4.3**：升级样板包 `burn_wipe.fxpkg` 加入 `scripts/eval.lua`（草稿只保留 1 个 `intensity` 参数，由 Lua 派生 3 个 Shader uniform），验证播放/Scrub/导出一致性与死循环/超内存拦截单测。

---

### 阶段 5（按需演进）：声明式 Multi-Pass 脚本编排

- 扩展 `manifest.json` 支持多命名 `shaders{}`；
- `LuaEffectParamEvaluator` 识别 `return { passes = { ... } }` 声明式命令表；
- `eval_transition()` / `eval_effect()` 按 `PassDispatch` 顺序循环从 `IGpuContext::texture_pool()` 借还 `"rt_*"` 临时纹理并调用 `custom_shader_renderer()->render()`，实现 Kawase Blur / 辉光 / 分时段复合转场。
