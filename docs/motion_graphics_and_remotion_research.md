# 排版 / Effect / 动画画面引擎初步考察（对标 Remotion）

> 状态：预研记录（2026-12-23 同步状态：文本与字幕排版引擎 Phase 1A/1B 已合入 `master`，剩余遮罩算子与 2D 矢量 `Generator` 归入 [next_priorities.md](./next_priorities.md)）
> 关联文档：[effect_package_design.md](./effect_package_design.md)、[subtitle_and_font_design.md](./subtitle_and_font_design.md)、[draft_v1_design.md](./draft_v1_design.md)、[render_plan_architecture.md](./render_plan_architecture.md)、[roadmap.md](./roadmap.md)

---

## 1. 考察背景与核心结论

**考察目标**：评估当前 YACut 的 `.yafx` 动态特效包 + Lua 5.4 纯函数沙箱 + `AnimTrack<T>` 动画系统，能否直接支撑 [Remotion](https://www.remotion.dev/) 风格的程序化动效（Motion Graphics / 信息图 / UI 卡片 / 动态排版 / 数据可视化），并明确后续演进边界。

**核心结论**：

1. **当前不能直接覆盖 Remotion 的全部动效**。YACut 当前的 `.yafx` + Lua 引擎本质上是 **GPU 像素级后处理 / 转场 / 多 Pass 着色器管线**（After Effects 特效 / Shadertoy 模型），而 Remotion 的核心生产力来自 **浏览器排版引擎与动态场景树**（React + HTML/CSS/SVG/Canvas + Chromium）。
2. **优势区间互补**：
   - **滤镜、转场、光效、故障风、模糊/辉光、程序化 Shader 背景**：YACut **已完全支持**，且在性能（实时 60fps 预览 + 硬件零拷贝导出）、体积（零 Chromium 依赖）和专业色彩链路（HDR / 10-bit / `RGBA16F` / OCIO v2）上远超 Remotion。
   - **动态排版、卡片 UI、毛玻璃弹窗、逐字/卡拉 OK 字幕、数据图表、组件循环编排**：**当前做不了**，缺口不在 Lua 算力，而在于缺少**文本排版光栅化**、**Lua → 2D 矢量/布局声明式绘制链路**以及**`Generator` / `MaskApplyOp` 落码**。
3. **演进可行性高**：YACut 的每帧纯函数无状态哲学（`f(t) -> output`，保证随机 `scrub` / 并发导出确定性）与 Remotion 的 `f(frame) -> UI` 高度一致；且仓库已内置 MIT `third_party/thorvg`（v1.0.0）并预留了 `EffectKind::generator`（`src/yacut/effect/effect_manifest.hpp`），无需引入浏览器即可按最小成本演进为“原生 GPU 性能版 Remotion”。

---

## 2. 架构模型本质对比

| 维度 | Remotion | YACut 当前（`.yafx` + Lua 5.4） |
|---|---|---|
| **核心渲染链路** | React (JS) → DOM/CSS/SVG/Canvas/WebGL 场景树 → Chromium 排版与光栅化 → 逐帧截图编码 | Lua 5.4 纯函数沙箱（默认 10,000 指令 / 2 MiB，`src/yacut/effect/lua_effect_evaluator.hpp`）→ 输出最多 16 个 Fragment Shader `PassDispatch`（`src/yacut/effect/effect_evaluator.hpp`）→ GPU 逐像素着色 |
| **时间与状态模型** | 每帧纯函数 `useCurrentFrame()`，天然支持并行渲染与随机 Seek | **一致**：每帧注入全新 `_ENV`，100% 纯函数隔离，天然支持精确 `scrub` 与无锁并发 |
| **核心强项** | Flexbox/Grid 自动排版、Web 字体与富文本、SVG 路径动画、现成图表生态（D3/Recharts）、组件化循环编排 | 多 Pass GPU Shader、实时 60fps 预览、10-bit/HDR/ACES 2.0 色彩管理、硬编解码零拷贝、轻量单二进制部署 |
| **核心短板** | 依赖重型 Chromium、渲染吞吐低、HDR/专业色彩链路弱 | Lua 目前只能计算 Uniform 和编排 Shader Pass，**不能绘制 2D 矢量路径、不能排版测量文字、不能动态生成子图层** |

---

## 3. 按 Remotion 典型动效分类的能力映射

| # | Remotion 典型动效场景 | 当前支持度 | 现状与源码依据 |
|---|---|---|---|
| 1 | **转场、滤镜、辉光、模糊、色散、故障风、波纹、3D/SDF 程序化背景** | **完全支持（强项）** | `.yafx` 支持最多 16 Pass、`prev_pass`、`scale` 降采样、包内静态纹理 `package_asset`；Lua 5.4 可计算任意波形/物理阻尼曲线驱动 Shader Uniform。 |
| 2 | **基础 2D 变换（位移/缩放/旋转/裁剪/透明度/6 种混合模式/空间贝塞尔路径）** | **大部分支持** | `AnimTrack<T>`（`src/yacut/core/animation/anim_track.hpp`）已支持空间路径、贝塞尔曲线、Oklab/HSV 颜色插值、字符串打字机/编辑距离插值；但目前 Lua 只能控 Shader Uniform，不能直接改写图层 `Transform` 或动态派生子图层。 |
| 3 | **预制 Lottie / 静态 SVG 贴纸与图形** | **已支持** | 仓库内置 `third_party/thorvg`（v1.0.0），`svg_image_decoder.cpp` / `lottie_decoder.cpp` 已支持静态 SVG 与 Lottie 动画解码。 |
| 4 | **代码驱动矢量动画（SVG 描边进度 `stroke-dashoffset`、动态柱状图/折线图、仪表盘/进度条）** | **暂不支持** | ThorVG 目前仅接在资产解码层，未向 Lua 暴露程序化 2D 绘图接口；纯靠 Fragment Shader（SDF）手写图表开发与维护成本过高。 |
| 5 | **动态排版、自适应卡片 UI、逐字/逐词卡拉 OK 字幕、代码高亮动效** | **部分支持（文本/字幕已落地）** | Phase 1A/1B 文本排版与字体光栅化引擎（FreeType + HarfBuzz + SheenBidi + libunibreak + ThorVG COLRv1，见 [subtitle_and_font_design.md](./subtitle_and_font_design.md)）及 `TextRenderOp`（富文本 `spans`、逐字 `animators`、局部 `.yafx` 与关键帧动画）已合入 `master`；剩余缺口为自适应复杂卡片布局（Flex/Stack）与向 Lua 暴露 `measure_text`。 |
| 6 | **遮罩 / 轨道蒙版（文字镂空、矢量形状裁剪视频）** | **暂不支持** | `MaskApplyOp`（`src/yacut/editor/ops/effect_op.cpp`）当前仍为直通占位（`pass_through`）。 |
| 7 | **组件化与循环编排（`for` 循环动态生成 50 个 `<Sequence>` / 条件分支）** | **建议放外层** | Draft v1 JSON 为静态声明式时间线；此类编排更适合放在引擎外层（TS / Python / Lua DSL 编译为 Draft JSON），而非塞进每帧渲染沙箱。 |

---

## 4. 核心缺口分析

若要支撑 80%+ 的 Remotion 风格画面与动效，当前系统缺少 4 块关键能力：

1. **文本塑形、测量与光栅化引擎**
   - 没有 `measure_text(text, font, size, max_width)` 与富文本/逐字 glyph 布局信息，就无法实现自适应背景卡片、逐词高亮字幕、数字滚动与代码打字机等高频动效。
2. **声明式 2D 矢量/布局绘制链路（`EffectKind::generator` + ThorVG）**
   - `EffectKind::generator` 已在 `effect_manifest.hpp` 预留，但 `EffectOp` 目前仍强依赖单输入帧 `inputs[0]`（`effect_op.cpp`），尚未打通无输入帧的纯生成节点。
   - Lua 沙箱目前只能返回 `EffectEvalPlan`（Shader Pass 列表），缺少返回**纯数据声明式 2D Scene / DrawList**（圆角矩形、贝塞尔路径、描边裁剪 `trim_start/trim_end`、线性/径向渐变、文本块、简单 Stack/Flex 盒子）的能力。
3. **遮罩算子（`MaskApplyOp`）**
   - 缺少将矢量/文本/Alpha 通道作为轨道遮罩裁剪下层视频的能力（例如“大字镂空透出视频画面”、“圆角卡片裁剪视频缩略图”）。
4. **物理弹簧曲线（`spring`）与时间线编排分层**
   - Remotion 高频使用闭式阻尼弹簧 `spring(frame, fps, {damping, stiffness, mass})`；该公式为纯数学闭式函数，无状态且与精确 Seek 完全兼容，适合直接内置于 `AnimTrack` 缓动与 Lua 沙箱辅助库中。
   - 多 `<Sequence>` 循环编排与模板复用不应进入每帧渲染循环，应作为 **Draft 生成层（上层 DSL / SDK）** 编译产出标准 Draft JSON。

---

## 5. 建议的分阶段演进路线

不引入 Chromium，顺着现有渲染图架构逐步扩展：

```text
[上层编排 DSL (TS/Python/Lua)] ──编译──▶ Draft v1 JSON (静态时间线 + AnimTrack)
                                              │
                                              ▼
                                      YACut RenderPlan
                                              │
        ┌─────────────────────────────────────┼─────────────────────────────────────┐
        ▼                                     ▼                                     ▼
  [ClipDecode / ImageLoad]        [Generator (.yafx Lua)]                     [TextOp / Subtitle]
                                    │                                               │
                                    ▼ 声明式 2D DrawList + measure_text()           ▼
                              [ThorVG 矢量光栅化] ──────────────────────────▶ [文本/字形光栅化]
                                    │                                               │
                                    └──────────────┬────────────────────────────────┘
                                                   ▼ GPU Texture (RGBA16F)
                                        [.yafx Multi-Pass GPU Shader]
                                      (阴影 / 发光 / 毛玻璃 / 3D 透视 / 色散)
                                                   │
                                                   ▼
                                     [MaskApplyOp / CompositorOp (6 BlendModes)]
```

- **Phase 1（低成本立即可做）**：
  - 上层编排：提供轻量脚本/DSL 工具链，将组件化循环逻辑编译为 Draft v1 JSON；
  - 动画原语：在 `AnimTrack` 与 Lua 沙箱内置闭式 `spring()` 缓动函数；
  - 遮罩补齐：落地 `MaskApplyOp`（GPU Alpha/Luma 遮罩混合）。
- **Phase 2（文本与排版基石）**：
  - 按 [subtitle_and_font_design.md](./subtitle_and_font_design.md) 落地 HarfBuzz + FreeType + SheenBidi 文本排版引擎与 `TextOp`；
  - 暴露只读、带缓存的 `measure_text()` 给排版与 Generator 使用。
- **Phase 3（程序化 2D 矢量与 UI 卡片）**：
  - 打通 `EffectKind::generator` 无输入执行路径；
  - 扩展 Lua 沙箱输出声明式 2D `DrawList`（矩形/圆角/路径/描边进度/渐变/文本节点 + 轻量 Flex/Stack 布局），由内置 **ThorVG** 光栅化为 GPU 纹理，并可直接串联 `.yafx` 多 Pass GPU Shader 做后处理（阴影、毛玻璃、发光、畸变）。

---

## 6. 关键架构红线与待决策项

1. **严格守住纯函数确定性**：无论引入 2D DrawList 还是 `spring()`，必须坚持“输入仅依赖 `(t, duration, canvas_size, args)`、禁止跨帧可变状态”，否则会破坏 `scrub` 随机定位与多线程帧级并行导出。
2. **沙箱资源预算评估**：当前 Lua 沙箱默认限制 `max_instructions = 10,000`、`max_memory_bytes = 2 MiB`。引入包含数十个柱状图/文字节点的 2D DrawList 后，需要评估是否对 `generator` 类型适当放宽预算（或将高频数学/布局计算下沉到 C++ 宿主函数）。
3. **布局引擎选型**：简单 UI 卡片/字幕条用自研轻量 `HStack / VStack / Padding / Align` 盒模型即可覆盖大多数场景；若未来需要完整 CSS Flexbox 语义，可评估引入 MIT 许可的 Yoga（C++）作为纯布局求解器。
4. **ThorVG 光栅化缓存与性能**：静态或低频变化的矢量/文本子图应基于内容哈希做纹理缓存，避免 60fps 导出时对未变化文字/图形重复 CPU 光栅化与纹理上传。
