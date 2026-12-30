# 并行执行计划 A：`MaskApplyOp` 遮罩合成、跨轨蒙版与调节层实现规范

> **状态**：执行规范定稿（Swarm 并行任务 A）  
> **关联文档**：[next_priorities.md](./next_priorities.md) (`P1-4`) · [render_plan_architecture.md](./render_plan_architecture.md) · [draft_v1_design.md](./draft_v1_design.md) · [fframes_and_skia_vector_research.md](./fframes_and_skia_vector_research.md)

---

## 1. 任务目标与并行隔离红线（File Ownership）

**核心目标**：替换 `eval_mask_apply` 单输入透传占位，完整落地跨平台一致（Metal / Vulkan / CPU）的 `MaskApplyOp`（Alpha / InvAlpha / Luma / InvLuma 四种遮罩模式）、跨轨蒙版（Track Matte，含帧内 `NodeId` 记忆化单次求值）与调节层（Adjustment Layer），并打通 Draft v1 JSON 编解码、环路强校验与端到端单测。

### Swarm 三路并行文件边界契约（严禁越界）

- **本任务独占修改 / 新增范围**：
  - `src/yacut/core/runtime/render_plan.{hpp,cpp}`、`src/yacut/core/runtime/render_plan_cache.cpp`
  - `src/yacut/draft/*`、`docs/schema/draft.v1.schema.json`
  - `src/yacut/editor/ops/mask_apply_op.cpp`（新增）、`src/yacut/editor/ops/effect_op.cpp`（仅移除旧 `eval_mask_apply` 占位）、`src/yacut/editor/CMakeLists.txt`
  - `src/yacut/platform/apple/metal_mask_renderer.mm`（新增）
  - `src/yacut/platform/vulkan/shaders/mask_apply.frag`（新增）、`src/yacut/platform/vulkan/vulkan_mask_renderer.cpp`（新增）
  - `src/yacut/platform/common/cpu_renderer.{hpp,cpp}`
  - `tests/unit/mask_apply_test.cpp`（新增）与 `tests/CMakeLists.txt`（或 `tests/unit/CMakeLists.txt`）
- **严禁触碰（归属任务 B / 任务 C）**：
  - 严禁修改 `src/yacut/effect/*`、`src/yacut/pipeline/*`、`src/yacut/text/*`、`src/yacut/cli/*`、`third_party/*`、`cmake/Packaging.cmake`、`scripts/package/*`。
- **3 处共享薄胶水文件操作约定（仅末尾追加，勿重排现有代码）**：
  - `src/yacut/hal/renderer.hpp`：在 `IRenderer` 前追加 `MaskMode`、`MaskApplyRequest`、`IMaskRenderer`，并在 `IRenderer` 内末尾追加 `virtual IMaskRenderer* mask_renderer() noexcept { return nullptr; }`；
  - `src/yacut/platform/apple/{CMakeLists.txt, metal_renderer.hpp, metal_renderer.mm}`：仅注册 `metal_mask_renderer.mm` 并暴露 `mask_renderer()`；
  - `src/yacut/platform/vulkan/{CMakeLists.txt, vulkan_renderer.hpp, vulkan_renderer.cpp}`：仅注册 `mask_apply.frag`、`vulkan_mask_renderer.cpp` 并暴露 `mask_renderer()`。

---

## 2. 图形数学与几何对齐硬契约

### 2.1 画布空间几何对齐（Canvas-Space Transform Alignment）
- **严禁直接按局部纹理 UV 逐像素硬乘**：主画面（如 `1920×1080` 视频）与蒙版源（如 `620×180` 紧凑 `TextRenderOp` 大字或贴纸，带各自的 `translate / scale / rotate / sizing_mode / tex_scale / content_rect / crop`）分辨率与变换均不同。
- `MaskApplyOp` 必须对齐 `TransitionOp` 的画布归一化语义：
  1. 输出纹理分辨率恒为 `(canvas_width, canvas_height)`；
  2. 主图层 `content` 与蒙版图层 `matte` 各自通过 `fit_transform_matrix(...)` 计算画布空间 4×4 变换矩阵（求逆后在 Shader / CPU 内核中将画布像素坐标映射回各自源纹理 UV，越出 `[0, 1]` 或 `crop_rect [u0, v0, u1, v1]` 边界处采样值严格为 `(0, 0, 0, 0)`）；
  3. 经过 `MaskApplyOp` 输出的图层在进入下游 `CompositorOp` 时，必须置 `CompositorLayerDesc::is_transition_output = true`（表示已在画布空间完成自身 `transform/crop/opacity` 归一化，防止外层 `CompositorOp` 二次叠加主片段变换）。

### 2.2 线性 `RGBA16F` Premultiplied Alpha 遮罩公式（HDR 保真）
YACut 工作空间为 Premultiplied Alpha（GPU 默认 `RGBA16F` 线性光，或 `BGRA8` SDR）。设画布某像素采样到的蒙版预乘颜色为 $M = (M_r, M_g, M_b, M_a)$、蒙版图层不透明度为 $O_m \in [0, 1]$，主图层采样预乘颜色为 $C = (C_r, C_g, C_b, C_a)$、主图层不透明度为 $O_c \in [0, 1]$：

- 先计算有效蒙版采样：$M' = M \times O_m$
- 按 `MaskMode` 计算标量遮罩权重 $w \in [0, 1]$：
  - `MaskMode::alpha`：$w = \text{clamp}(M'_a,\; 0.0,\; 1.0)$
  - `MaskMode::inv_alpha`：$w = 1.0 - \text{clamp}(M'_a,\; 0.0,\; 1.0)$
  - `MaskMode::luma`：$w = \text{clamp}(0.2126 M'_r + 0.7152 M'_g + 0.0722 M'_b,\; 0.0,\; 1.0)$（预乘空间下透明像素 $M'_r=M'_g=M'_b=0$，天然权重为 0）
  - `MaskMode::inv_luma`：$w = 1.0 - \text{clamp}(0.2126 M'_r + 0.7152 M'_g + 0.0722 M'_b,\; 0.0,\; 1.0)$
- **最终输出像素**：
  $$\text{Out}_{rgba} = (C \times O_c) \times w$$
  > **铁律**：**严禁**对 $C_{rgb}$ 施加 `[0, 1]` 上限截断，必须无损保留 `RGBA16F` 中 `> 1.0` 的线性 HDR 高光值，同时严格维持 Premultiplied Alpha 不变量。

### 2.3 空帧 / EOS 退化规则
- 若 `content` 输入状态为 `no_material` 或 `end_of_stream`：直接返回 `NodeOutputs::no_material()`（零 GPU 提交）；
- 若 `content` 正常，但 `matte` 输入状态为 `no_material` 或 `end_of_stream`（当前时刻蒙版轨无活跃片段）：
  - `alpha` / `luma` 模式：$w \equiv 0$，直接返回 `NodeOutputs::no_material()`（全透明）；
  - `inv_alpha` / `inv_luma` 模式：$w \equiv 1$，将 `content` 按 `content_layer` 归一化至 `(canvas_width, canvas_height)` 输出（与 `TransitionOp` 的 `normalize_to_canvas` 一致）。

---

## 3. 逐层代码落点说明

### 3.1 HAL 层（`src/yacut/hal/renderer.hpp`）
- 新增枚举与请求结构：
  ```cpp
  enum class MaskMode : std::uint8_t {
    alpha = 0,
    inv_alpha = 1,
    luma = 2,
    inv_luma = 3,
  };

  struct MaskApplyRequest {
    RenderLayer content;
    RenderLayer matte;
    MaskMode mode = MaskMode::alpha;
    TextureDescriptor output;
    ColorInfo output_color;
    std::chrono::nanoseconds pts{0};
    std::uint64_t epoch = 0;
  };

  class IMaskRenderer {
   public:
    IMaskRenderer() = default;
    IMaskRenderer(const IMaskRenderer&) = delete;
    IMaskRenderer& operator=(const IMaskRenderer&) = delete;
    virtual ~IMaskRenderer() = default;

    virtual core::Task<core::Expected<RenderResult>> render(const MaskApplyRequest& request,
                                                            const core::VideoToken& token) = 0;
  };
  ```
- `IRenderer` 新增虚方法：`virtual IMaskRenderer* mask_renderer() noexcept { return nullptr; }`。

### 3.2 三端渲染后端（Metal / Vulkan / CPU）
1. **Apple Metal（`src/yacut/platform/apple/metal_mask_renderer.mm`）**：
   - 复用 `MetalGpuContext::executor()` 与 `texture_pool(request.output)`；
   - 编写内联 MSL 片段着色器：传入 `content_inv_mvp`、`matte_inv_mvp`（画布 NDC/UV → 图层局部 UV 的逆变换）、各自 `crop_rect`、`opacity` 与 `mode`，单次 RenderPass 产出 `RGBA16F` / `BGRA8`（及 `cpu_buffer` 回读形态）。
2. **Vulkan（`src/yacut/platform/vulkan/shaders/mask_apply.frag` + `vulkan_mask_renderer.cpp`）**：
   - 顶点着色器直接复用现有 `custom_fullscreen.vert`（输出左上原点 `v_uv ∈ [0, 1]`）；
   - `mask_apply.frag` 使用 UBO / PushConstants 传入两路逆变换矩阵、裁剪框、透明度与 `mode`，绑定 `binding 1 = u_content`、`binding 2 = u_matte`；在 `CMakeLists.txt` 中通过 `yacut_compile_vulkan_shader` 编译为 SPIR-V C 头文件。
3. **CPU 兜底（`src/yacut/platform/common/cpu_renderer.{hpp,cpp}`）**：
   - `DesktopCpuRenderer` 实现 `hal::IMaskRenderer` 并覆写 `mask_renderer()` 返回 `this`，基于现有 CPU 双线性逆矩阵采样在 `BGRA8` 上实现严格一致的 4 种 `MaskMode`。

### 3.3 `RenderPlan`、帧内 `NodeId` 记忆化与 L1 缓存刷新
- **`src/yacut/core/runtime/render_plan.hpp`**：
  - 扩展 `MaskApplyOp`：携带 `MaskMode mode`（或 core 等价枚举）、`canvas_width`、`canvas_height`、`logical_canvas_width`、`logical_canvas_height`、`CompositorLayerDesc content_layer`、`CompositorLayerDesc matte_layer`；
  - 扩展 `TrackModifierSpec`：`MaskMode matte_mode = MaskMode::alpha`（替代原 `bool matte_invert`，保持语义超集）与 `bool is_guide_track = false`（仅作为遮罩源、不直接进入主 `CompositorOp`）。
- **`src/yacut/core/runtime/render_plan.cpp`**：
  - **必做修复（帧内 `NodeId` 记忆化）**：在 `PlanCompiler` 内新增按 `(SequenceSpec*, TrackId)` 索引的当帧已编译轨道表 `compiled_tracks_`，确保某轨道既被多处 `matte_source_track` 引用时返回**同一个 `NodeId`**（`execute_render_plan` 经 `NodeEvalSlot` 单帧仅求值 1 次）；
  - 当 `modifier->is_guide_track == true` 时，跳过推入可见 `pending` 合成层列表（但仍可在被 `matte_source_track` 引用时按需编译）；
  - 在 `is_adjustment_layer` 分支补齐 `effect_params_->eval_effect(...)` 的 `bypass` 与 `evaluated_args` 求值。
- **`src/yacut/core/runtime/render_plan_cache.cpp`**：
  - 为 `CachedRenderPlanBuilder` 补齐 `MaskApplyOp` 内 `content_layer` / `matte_layer`（含 `text_content_rect`）与调节层 `EffectOp` 的 L1 参数原地刷新，并更新 `dump_render_plan()`。

### 3.4 算子实现（`src/yacut/editor/ops/mask_apply_op.cpp`）
- 从 `effect_op.cpp` 移除 `eval_mask_apply` 占位，在 `ops/mask_apply_op.cpp` 实现完整 `eval_mask_apply()`：
  - 填充 `content` 与 `matte` 的 `text_content_rect`（若源为 `native_size` 文本片段，对齐 `compositor_op.cpp:64` 逻辑，确保大字镂空锚点零偏移！）；
  - 处理 EOS 退化并调用 `ctx.renderer.mask_renderer()->render(...)`。

### 3.5 Draft v1 模型、强校验与编译器（`src/yacut/draft/*`）
- **草稿 JSON 语法（`tracks[]` 内 `kind: "video"` 轨道可选属性）**：
  - 跨轨遮罩：`"matte": { "track": "v_text_mask", "mode": "alpha" | "inv_alpha" | "luma" | "inv_luma", "port": 0 }`；
  - 辅助遮罩隐身轨：`"guide": true`（默认 `false`；另外当某轨未显式写 `"guide": false` 且可由用户显式设为 `true` 控制不上屏——建议要求显式声明 `"guide": true` 以保持轨道可见性直观确定、零隐式副作用！）；
  - 调节层轨：`"adjustment": true` + 轨道级 `"effects": [ { "id": "fx_grade", "asset": "..." } ]`（搭配轨道上的空/占位区间 `clips` 或整轨生效语义：为兼容时间区间控制，允许调节层轨道放置 `"type": "adjustment"` 无 `asset` 区间片段以精确控制调节层在时间轴上的生效窗口 `[start, end)` 与 `effects[]`！）。
- **校验器（`draft_validator_tracks.cpp` + `docs/schema/draft.v1.schema.json`）**：
  - 校验 `matte.track` 存在于同级 `tracks[]` 且 `kind == "video"`；
  - 禁止自遮罩（`matte.track == track.id`）及 **DFS 有向图环路检测**（发现 `A -> B -> A` 环路时报 `MATTE_DEPENDENCY_CYCLE` error）；
  - 校验 `guide` / `adjustment` 仅允许出现在 `video` 轨道上。
- **编译器（`draft_compiler.cpp` & `editor.cpp`）**：
  - 编译生成 `TrackModifierSpec`（`matte_source_track`、`matte_source_port`、`matte_mode`、`is_guide_track`、`is_adjustment_layer`、`adjustment_effects`），并将调节层特效实例同步注册入 `DraftIdRegistry` 与 `build_effect_params()`。

---

## 4. 分步执行与验收清单

1. **Step 1**：完成 `hal/renderer.hpp` + Metal / Vulkan / CPU 三端 `IMaskRenderer` 实现并通过编译（`-Werror` 零警告）；
2. **Step 2**：完成 `RenderPlan` 记忆化、`CachedRenderPlanBuilder` L1 热刷与 `ops/mask_apply_op.cpp`；
3. **Step 3**：完成 Draft v1 JSON 解析/序列化、Schema、DFS 环路校验与 `draft_compiler` 调节层/蒙版接线；
4. **Step 4**：编写 `tests/unit/mask_apply_test.cpp`，覆盖：
   - 4 种 `MaskMode` 像素数值精度（CPU & 当前平台原生 GPU，含 `RGBA16F` `> 1.0` HDR 高光不截断验证）；
   - `TextRenderOp` 紧凑大字（带位移与缩放）镂空下层视频的画布坐标对齐；
   - 两条轨道共享同一 `guide: true` 蒙版轨时，蒙版源算子单帧求值次数严格为 `1`；
   - 调节层收口下层多轨画面施加 `.yafx` 滤镜；
   - `draft_validator` 拦截不存在蒙版轨、音频蒙版轨与 `A -> B -> A` 循环依赖；
   - L1 `update_params()` 动态修改蒙版文字位置/透明度零 rebuild 即时生效；
5. **Step 5**：全量运行 `ctest --output-on-failure` 确保 100% 通过，在独立分支提交清晰 Commit。
