# 集成执行计划 3（Wave 2 Integration Track）：编辑器 `GeneratorOp`、`CanvasPass` + 多端口 GPU 执行管线与端到端验收规范

> **状态**：执行规范定稿（Wave 2 集成收口轨道 — 归属 `editor-author`，在 Wave 1 Track A 与 Track B 双双合入 `master` 后立即启动）  
> **涵盖里程碑**：Milestone 2 + Milestone 3 + Milestone 4 全链路 GPU 闭环合拢、CLI 结构化诊断、Showcase 草稿与设计文档同步  
> **前置依赖**：[plan_lua_vector_dsl_and_canvas_pass.md](./plan_lua_vector_dsl_and_canvas_pass.md)（Track A）与 [plan_draft_generator_and_multi_outlet_ir.md](./plan_draft_generator_and_multi_outlet_ir.md)（Track B）已合入 `master`  
> **关联文档**：[fframes_and_skia_vector_research.md](./fframes_and_skia_vector_research.md) · [draft_v1_schema_guide.md](./draft_v1_schema_guide.md) · [effect_package_design.md](./effect_package_design.md)

---

## 1. 任务目标与文件范围（File Ownership）

**核心目标**：将 Wave 1 落地的 **底层 `yacut::vector` + 四模块双模 Lua DSL / `CanvasPass` 求值器（Track A）** 与 **草稿 `inline_effect` / `GeneratorOp` / `EffectId -> NodeId` 多端口 IR（Track B）** 在 `yacut_editor` 与 `yacut_cli` 层彻底接通，实现：
1. `editor.cpp` L3 内联特效（`inline_effect`）与矢量资产（内联/外部 `.svg`、`.lot`）的 **单资产内容 SHA-256 增量编译缓存**、外部 `.yafx` 命名多输出端口绑定及 `yacut validate --json` GLSL/Lua/SVG 行级结构化诊断；
2. `ops/generator_op.cpp`（`eval_generator`）：视口自适应超采样（`raster_scale` 推镜放大 10 倍不糊）、静态贴纸 $O(1)$ GPU 纹理缓存、L1 `vector_style`（`trim_*` 描边生长与 `#id` 关键帧改色）、紧凑 `content_rect` 汇报及 `editor_bounds.cpp` 精准 `hit_test()` OBB 拾取；
3. `execute_yafx_package()` 升级支持 **`PassKind::vector_canvas` 与 `PassKind::custom_shader` 共享线性 `RGBA16F` `"rt_*"` 纹理池混排**（含 CPU Raster 兜底）与 **1..N 多输出端口 `NodeOutputs` 导出**（含 `"input_a"` / `"input_b"` 零显存拷贝引用透传与死 RT 活性保护）；
4. 端到端真 GPU 像素级单测、第 30 号全景展示草稿与公开文档同步。

### Wave 2 修改 / 新增文件清单

- `src/yacut/editor/CMakeLists.txt`（注册 `ops/generator_op.cpp` 并确保 `PRIVATE yacut::vector` 链接就绪）
- `src/yacut/editor/editor_content.hpp`、`src/yacut/editor/editor_runtime.hpp`、`src/yacut/editor/editor.cpp`
- `src/yacut/editor/editor_bounds.cpp`
- `src/yacut/editor/render_node_evaluator.cpp`（替换 Wave 1 5 行编译桩为真实 `eval_generator`，并在 `scan_prewarm_window` 中跳过 `clip.is_generator`）
- `src/yacut/editor/ops/ops.hpp`、`src/yacut/editor/ops/op_context.cpp`
- `src/yacut/editor/ops/generator_op.cpp`（新增）
- `src/yacut/editor/ops/transition_op.cpp`、`src/yacut/editor/ops/effect_op.cpp`、`src/yacut/editor/ops/compositor_op.cpp`、`src/yacut/editor/ops/mask_apply_op.cpp`
- `src/yacut/cli/cmd_draft.cpp`（`yacut validate [--json]` 内联 GLSL / Lua / SVG 行级编译预检）
- `tests/unit/generator_multi_outlet_e2e_test.cpp`（新增）与 `tests/CMakeLists.txt`
- `tests/data/drafts/30-preview-generator-lua-vector-multi-outlet-720p.json`（新增）
- `docs/draft_v1_schema_guide.md`、`docs/effect_package_design.md`（同步新增语法与四模块 DSL/程序化画笔规范）

---

## 2. 逐层集成技术规格

### 2.1 `editor.cpp` L3 单资产 SHA-256 增量编译、命名多端口解析与 CLI 诊断

1. **L3 `AssetKind::inline_effect` 编译与去重缓存**：
   - 编写无损转换函数 `to_inline_effect_spec(std::string_view asset_id, const draft::DraftInlineEffect& src) -> effect::InlineEffectSpec`（完整映射 `kind`、`bounds_padding`、`view_box`、`outputs`、`params`[含 `is_json`]、`glsl_source`、`entry_point`、`entry_shader_name`、`shaders`、`script_source`、`script_function`、`svgs`、`textures`、`uniform_map`）；
   - 计算该 `DraftInlineEffect` 的规范化内容 SHA-256 指纹：先在 `EditorRuntime` 持有的内联指纹表（或 `runtime_->effect_packages`）按内容哈希查找已编译 `std::shared_ptr<const effect::EffectPackage>`；
   - **增量保底不变量**：仅当该内联资产内容 SHA-256 未命中时才调用 `effect::compile_inline_effect_package(spec, &shader_diags)` 并存入 `runtime_->effect_packages`；当 AI 或用户在草稿中热改其中 1 个内联生成器的 Lua / GLSL 代码重新 `load()` 时，其余未变组件的 `EffectPackage`（及其关联的 `EffectGpuCache` Metal/Vulkan PSO！）与所有视频轨的 `ClipDecodeSession` 100% 原地复用！
   - 编译失败时：将带行号的 `ShaderCompileDiagnostic` 格式化拼入 `result.warnings`，并将引用该失败包的 `EffectOp` / `TransitionOp` / `GeneratorOp` 平滑降级（不崩溃、不中断其余轨道播放）。

2. **L3 矢量资产快照（`GeneratorAssetSnapshot`）**：
   - 对 `AssetKind::vector`（内联 `inline_svg` 或外部 `.svg` / `.lot` / `.json`）以及挂在 `ClipKind::generator` 上的外部 `.svg` / `.lot`：
     - 按单资产内容/路径缓存不可变 `VectorAssetRuntimeEntry`：
       - SVG：保存预展开前的原始 XML 文本、默认 `vector::SvgDocument`（供无 `vector_style` 覆写时 $O(1)$ 直取）、固有 `(intrinsic_width, intrinsic_height)` 及内容 `sha256`；
       - Lottie：保存 JSON 原始字节、资源目录路径、固有 `(width, height, fps, duration_sec, total_frames)` 及内容 `sha256`（注意：`vector::LottieAnimation` 内部 `skottie::Animation::seekFrame` 带状态，因此在 `OpContext` 按 `ClipId` 或线程局部实例持有轻量 `LottieAnimation`，或加轻量锁调用 `record_frame_scene(frame_index)` 产出无状态不可变 `VectorScene`！）；
   - 随 `EditorContent` / `EditorRuntime` 发布只读 `GeneratorRuntimeSnapshot`，并据此精确校准每个 `GeneratorClipSpec`：
     - 若资产为 SVG/Lottie（固有宽高 `> 0`）或 `EffectPackage::manifest.view_box.has_value()`：`default_sizing_mode = core::LayerSizingMode::native_size`；
     - 若资产为无 `view_box` 的 `EffectPackage`（全屏背景/星空/噪波生成器）：`default_sizing_mode = core::LayerSizingMode::fit_canvas`。

3. **外部 `.yafx` 与 `inline_effect` 的多输出端口绑定校准**：
   - 在 `editor.cpp` 完成所有 `EffectPackage` 加载后：
     - 遍历 `next.clip_effects`、`next.track_modifiers`（`adjustment_effects`）与绑定特效包的 `generator_clips`，用真实 `pkg->manifest.outputs.size()` 回填 `ClipEffectSpec::output_count` 与 `GeneratorClipSpec::output_count`；
     - 遍历 `next.track_modifiers`：若 `mod.matte_source_port_name` 非空（如外部 `.yafx` 抠像包在草稿中写了 `"port": "mask"`），查找源节点对应 `EffectPackage::manifest.outputs` 中 `"mask"` 的下标写入 `mod.matte_source_port`（若端口名在外部 `.yafx` 中不存在，记录清晰 `warnings_` 并安全回退或置空蒙版）。
   - 同时检查 `editor.cpp:116` `audio_track_membership_equal()`：将 `clip.kind == draft::ClipKind::generator` 纳入无音频片段跳过分支，确保对含有 `generator` 片段的草稿调用 `update_params()` 100% 走 `l1_params` 零重建快车道！
   - 更新 `YACutEditor::dump_plan()`（`editor.cpp:1039`）补充 `core::GeneratorOp` 的可读诊断打印（输出 clip 名、asset 名、`sizing_mode`、`raster_scale`、`output_count` 与 `evaluated_args`）。

4. **`yacut validate [--json]` 内联源码行级诊断（`src/yacut/cli/cmd_draft.cpp`）**：
   - 在 `cmd_validate` 中，当 `parse_draft` 成功且 `doc.media` 含有 `AssetKind::inline_effect` 或内联 `svg` 时：
     - 对每个 `inline_effect` 调用 `effect::compile_inline_effect_package(spec, &diags)`（并在有 Lua 脚本时做一次字节码加载与 `EffectEvalPlan` 预检）；若失败，输出精确 JSON Pointer（如 `/assets/gen_chart/glsl`、`/assets/gen_chart/shaders/bloom` 或 `/assets/gen_chart/lua`）、错误码 `INLINE_SHADER_COMPILE_ERROR` / `INLINE_LUA_SYNTAX_ERROR` 以及包含 `line` / `column` 的错误消息与修复 `hint`；
     - 对每个内联 `svg` 调用 `vector::SvgDocument::parse(asset.inline_svg)`，若 XML 损坏则输出 `/assets/<id>/svg`、`INVALID_INLINE_SVG` error。

### 2.2 `ops/generator_op.cpp`（`eval_generator`）与 `editor_bounds.cpp` 几何拾取

1. **线程亲和与并发模型（`RenderNodeEvaluator::executor_for`）**：
   - CPU 阶段（Lua `evaluate()`、`SkPictureRecorder` 录制 `VectorScene`、SVG `apply_svg_style_overrides`、Skottie `record_frame_scene`）为 100% 纯 CPU 操作；
   - GPU 提交阶段（`ctx.renderer.vector_renderer()->render()` 与 `custom_shader_renderer()->render()`）严格运行在 `ctx.gpu_or_render_exec()`（即 `MetalGpuContext::executor()` / `VulkanGpuContext::executor()` 单线程 `SerialExecutor`）上，严守 Skia `GrDirectContext` 零锁单线程亲和契约！
   - 同时在 `RenderNodeEvaluator` 的 `scan_prewarm_window()` 中将 `clip.is_generator` 与 `clip.is_image || clip.is_text` 一并跳过，绝不为生成器片段创建 FFmpeg 解码预热任务。

2. **视口自适应物理分辨率（`raster_scale`）与静态 GPU 纹理缓存**：
   - 设贴纸固有逻辑设计尺寸为 $(W_0, H_0)$（来自 SVG `intrinsic_width/height`、Lottie `width/height` 或 `EffectManifest::view_box`）：
     - 最大物理边长上限 `max_dim = max_generator_texture_dim(ctx)`（桌面端 `8192`、移动端 `4096`，并与 `renderer.compositor_renderer()->query_capabilities().max_texture_width/height` 取 `min`）；
     - 期望物理尺寸：$(\text{raw\_w}, \text{raw\_h}) = (W_0 \times \text{op.raster\_scale},\; H_0 \times \text{op.raster\_scale})$；若任一边超过 `max_dim`，等比封顶缩放系数 $k = \min(1.0,\; \text{max\_dim} / \max(\text{raw\_w}, \text{raw\_h}))$，最终物理输出纹理尺寸 $(\text{target\_w}, \text{target\_h}) = (\max(1, \text{round}(\text{raw\_w} \cdot k)),\; \max(1, \text{round}(\text{raw\_h} \cdot k)))$；
     - **注意实际 `tex_scale` 对齐**：若触发了 `max_dim` 等比封顶，实际过采样率变为 $\text{eff\_scale} = \text{op.raster\_scale} \cdot k$；因 `CompositorOp` 中 `native_size` 的画布逻辑宽高由 `src_px / (tex_scale * canvas_scale)` 推导（`layer_geometry.cpp`），当未封顶时 `target_w / op.raster_scale == W_0` 精确还原逻辑尺寸；若触发超大倍率（如 `50x`）封顶，在 `OpContext` 记录该 Clip 当帧实际纹理缩放修正因子或让 `CompositorOp` 使用修正后的 `eff_tex_scale`，保证即使放大 50 倍触顶 8192，画布上的几何包围盒大小也 **零跳变**！
   - **静态贴纸 $O(1)$ GPU 纹理缓存（`OpContext::vector_texture_cache_`）**：
     - 对裸/内联 SVG 片段：当 `op.vector_style.is_identity() == true` 时，将 `op.raster_scale` 向上取整至 2 的幂次或 `0.25x` 量化档位（仅在静态缓存键上按档位或精确尺寸索引，有界 LRU 默认上限 `32` 条 / `128 MiB`）：命中缓存时 **0 XML 解析、0 Skia 绘制**，直接返回已缓存的 `RGBA16F` / `BGRA8` `FrameRef`！
     - 当 `!op.vector_style.is_identity()`（存在关键帧 `trim_start/end/offset` 或 `#id` 样式动画）时：调用 `vector::apply_svg_style_overrides(raw_xml, style)` -> `SvgDocument::parse` -> `VectorScene::from_svg`，直调 `ctx.renderer.vector_renderer()->render(...)`（无 GPU `vector_renderer()` 时自动回落 `CpuTextureStorage` + `VectorScene::rasterize_cpu(..., working_format, premultiplied)`）。

3. **Lottie GPU 直绘路径**：
   - 将片段 `op.local_ts` 按 `clip.overflow_policy` 映射为 `frame_index = clamp_or_wrap(local_sec * lottie.fps(), 0, total_frames)`；
   - 调用 `LottieAnimation::record_frame_scene(frame_index)` 录制当帧 `VectorScene`（`SkPicture`），直调 `ctx.renderer.vector_renderer()->render(...)` 输出线性 `RGBA16F` / `BGRA8` GPU 纹理（无 GPU 时走 `VectorScene::rasterize_cpu` 兜底），彻底告别旧 CPU 8-bit 逐帧软光栅上传！

4. **`EffectKind::generator`（`.yafx` / `inline_effect`）路径**：
   - 若 `pkg->manifest.view_box.has_value()`：
     - 计入 `manifest.bounds_padding`（发光/阴影外扩留白）：逻辑外框 $(W_{\text{pad}}, H_{\text{pad}}) = (W_0 + \text{pad.left} + \text{pad.right},\; H_0 + \text{pad.top} + \text{pad.bottom})$，乘以 `op.raster_scale`（受 `max_dim` 等比封顶）得到 `(out_w, out_h)`；
     - 计算归一化内缩 `content_rect = LayerCrop{ pad.left / W_pad, pad.top / H_pad, pad.right / W_pad, pad.bottom / H_pad }` 并写入 `ctx.set_clip_content_rect(op.clip_id, content_rect)`（扩展/复用原 `set_text_content_rect`，供 `CompositorOp` 与 `MaskApplyOp` 做 `native_size` 锚点补偿，确保带 `bounds_padding` 发光外扩的贴纸旋转中心 100% 锁定在 `view_box` 本体中心！）；
   - 若无 `view_box`：`(out_w, out_h) = (op.canvas_width, op.canvas_height)`；
   - 调用升级后的多端口 `execute_yafx_package_multi(...)`（`input_a = {}`, `input_b = {}`），返回单端口 `NodeOutputs::single(...)` 或多端口 `NodeOutputs::multi(...)`！

5. **`editor_bounds.cpp` 包围盒与 `hit_test()` 对接**：
   - 在 `BoundsSnapshot` 的 `VideoClipEntry` 中记录 `is_generator`、有效 `sizing_mode` 与固有逻辑尺寸 `(intrinsic_w, intrinsic_h)`：
     - `sizing_mode == native_size` 时传入 `(intrinsic_w, intrinsic_h)` 与 `geom_opts.sizing_mode = LayerSizingMode::native_size` 调用 `core::compute_layer_bounds(...)`；
     - `sizing_mode == fit_canvas` 时传入 `(snap.canvas_width, snap.canvas_height)`；
   - 确保 Review Deck UI 与 CLI `inspect-video --show-bounds` / `hit_test()` 在零 GPU 阻塞下即时拿到像素级精确的贴纸旋转包围盒！

### 2.3 `execute_yafx_package()` 多 Pass `CanvasPass` + 多端口 `NodeOutputs` 升级（`ops/transition_op.cpp` & `ops/effect_op.cpp`）

1. **多端口返回签名与字体注入**：
   - 在 `ops.hpp` 新增：
     ```cpp
     core::Task<core::Expected<std::vector<core::FrameRef>>> execute_yafx_package_multi(
         OpContext& ctx, const YafxExecRequest& request, const core::VideoToken& token);
     ```
     （原 `execute_yafx_package` 作为薄包装返回 `ports[0]`，保持 `TransitionOp` 调用干净无侵入）；
   - 在调用 `ctx.effect_evaluator->evaluate(...)` 前，若求值器为 `LuaEffectParamEvaluator`，向其同步最新 `ctx.font_snapshot()`，使 Lua `text.measure / break_lines` 与 `c:draw_text()` 自动支持草稿 L3 注册的自定义工程字体（`AssetKind::font`）！

2. **`PassKind::vector_canvas` 与 `PassKind::custom_shader` 统一纹理池接力**：
   - 移除函数入口处“无 `custom_shader_renderer()` 立即报错退出”的旧前置锁死：改为按实际 `eval_plan.passes` 按需检查——若某 Pass 为 `PassKind::custom_shader` 再要求 `custom_shader_renderer() != nullptr`；
   - 当 `pass.kind == effect::PassKind::vector_canvas` 时：
     - 目标尺寸 `(pass_w, pass_h)` 与 `out_desc = ctx.output_descriptor(pass_w, pass_h)` 计算方式与 `custom_shader` 完全一致；
     - **GPU 快路径**（`hal::IVectorRenderer* vec = ctx.renderer.vector_renderer(); vec != nullptr`）：
       构造 `hal::VectorRenderRequest { .scene = pass.vector_scene, .source_width = pass.vector_source_width, .source_height = pass.vector_source_height, .output = out_desc, .output_color = working_color, .clear_transparent = true, .pts = token.timeline_ts, .epoch = token.context.epoch }`，`co_await vec->render(vec_req, token)` 直接在共享 GPU 纹理池的线性 `RGBA16F`（或 `BGRA8`）纹理上零拷贝完成绘制！
     - **CPU 兜底路径**（`vec == nullptr`，如 `DesktopCpuRenderer`）：
       从 `ctx.cpu_bgra_pool(pass_w, pass_h)` 获取 `CpuTextureStorage` 缓冲，通过 `yacut::vector` 辅助接口在 CPU `SkSurfaces::WrapPixels` 上回放 `pass.vector_scene`（Premultiplied `BGRA8`），使纯 `--cpu` 模式下纯矢量 `.yafx` 生成器依然 100% 可渲染！
     - 产出的 `FrameRef` 存入 `intermediate_rts[pass.output]`（或 `final_rt`），紧接着下一个 `PassKind::custom_shader` 即可通过 `inputs = { u_vec = "rt_vec" }` 零拷贝采样该 `RGBA16F` 纹理施加 HDR Bloom / 毛玻璃混合 / 3D 透视 / 燃烧转场！

3. **死 RT 活性分析升级与零拷贝多端口组装（CRITICAL）**：
   - **活性保护修复**：原 `rt_read_before_overwrite(passes, pass_idx, rt_name)` 仅检查后续 `passes[j]` 是否读取 `rt_name`；升级为 `rt_is_live_after_pass(passes, eval_plan.exports, pass_idx, rt_name)`：
     - 若后续 Pass 会在被覆写前读取 `rt_name`，返回 `true`；
     - 若后续没有任何 Pass 再覆写 `rt_name`，**且 `eval_plan.exports` 中任一出口的 `source_ref == rt_name`**，必须返回 **`true`**（防止倒数第 2 个 Pass 产出的 `"rt_mask"` 在最后一个 Pass 执行完后被死 RT 回收器误删！）！
   - **组装 `1..N` 输出端口（含 `"input_a"` / `"input_b"` 零拷贝透传）**：
     按 `eval_plan.exports`（若 `DirectUniformEvaluator` 未填 `exports` 则默认 `{{"final", "final"}}`）依次解析每个端口：
     - `source_ref == "final"` -> 取 `final_rt`（即 `output == "final"` 的 Pass 产物）；
     - `source_ref == "input_a"` -> 直接取 `request.input_a`（`FrameRef` 原子引用计数 `+1`，**0 字节显存拷贝、0 GPU Pass 开销**！）；
     - `source_ref == "input_b"` -> 直接取 `request.input_b`；
     - `source_ref` 为 `"rt_<name>"` -> 取 `intermediate_rts.at(source_ref)`。
   - **`eval_effect` 多端口透传与降级保护（`ops/effect_op.cpp`）**：
     - 正常成功时：调用 `execute_yafx_package_multi`，`ports.size() == 1` 返回 `NodeOutputs::single`，`ports.size() > 1` 返回 `NodeOutputs::multi(std::move(ports))`；
     - 当 `op.bypass == true` 或执行降级且该节点声明了多出口（`RenderNode::output_count > 1`）时：`port 0` 透传 `inputs[0].frame`，其余 `port 1..(output_count-1)` 填充 `ctx.effect_gpu_cache().get_builtin_texture(hal::BuiltinTextureKind::transparent)`（若无自定义渲染器则复用 1x1 透明 CPU 帧），确保下游引用 `port 1` 的 `MaskApplyOp` 平滑收到全透明遮罩而绝不会因 `port >= outputs.ports.size()` 报 `ExecError::invalid_state`！

---

## 3. 端到端真 GPU 验收与全景展示草稿

### 3.1 `tests/unit/generator_multi_outlet_e2e_test.cpp` 四大硬核验收场景

在当前平台原生 GPU 后端（macOS Apple Metal `RGBA16F` 线性工作空间 + CPU 兜底双验）实跑 `YACutEditor` / `YACutGrabber` 像素级断言：

1. **场景 1（声明式 SVG 贴纸自适应超采样 & L1 `vector_style` 热更）**：
   - 加载内联 SVG 贴纸作为 `"type": "generator"` Clip，施加 `scale = 4.0` 放大，对比同份 SVG 挂在 `"type": "image"`（低分辨率位图拉伸）与 `"type": "generator"` 斜边过渡带梯度锐度，断言 `generator` 斜边清晰锐利且 `query_clip_bounds` / `hit_test` 精确命中贴纸紧凑 OBB；
   - 连续抓取两帧静态贴纸，断言命中 `OpContext` 矢量纹理缓存；
   - 调用 `editor->update_params(...)` 动态修改 `vector_style.trim_end`（`0.0 -> 0.5 -> 1.0`）与 `overrides["#badge"].fill`，断言 `editor->last_change_level() == DraftChangeLevel::l1_params`、`editor->rebuild_count() == 1`（零管线重建），且画面描边像素覆盖率随 `trim_end` 单调增长、目标节点颜色精确切换。
2. **场景 2（`fframes` 声明式 `svg.render` + `anim.timeline` + `text.break_lines` + 结构化 `"json"` 图表）**：
   - 单份草稿内联 `"kind": "inline_effect"`, `"effect_kind": "generator"`，传入 `"type": "json"` 多柱状图业务数组 `[{"label": "Q1", "val": 45}, {"label": "Q2", "val": 92}, ...]`，验证多帧弹簧入场动画、长标题自动折行高度自适应与 `yacut validate --json` 零错误通过（并附带一组故意在 `inline_effect` 第 4 行写错 GLSL / Lua 的反向用例，断言 `yacut validate --json` 精确输出行号 `4`！）。
3. **场景 3（命令式 `canvas.render` + `path:pos_tan` + 内置 `canvas.shader` SkSL & `canvas.noise` 画笔 + `VectorPass -> ShaderPass` 线性 HDR Bloom）**：
   - Pass 1（`PassKind::vector_canvas -> "rt_vec"`）：用 `canvas.path` + `trim` + `pos_tan` 绘制弯折生长箭头，并用 **`canvas.shader`（含 `> 1.0` 超白 HDR 发光颜色 `{3.0, 1.5, 0.4, 1.0}` 的 SkSL 程序化条纹画笔，嵌套 `canvas.noise` 湍流子画笔）** 绘制笔触；
   - Pass 2（`PassKind::custom_shader -> "final"`）：采样 `"rt_vec"` 做邻域光晕扩散叠加；
   - 在 `WorkingColorSpace::bt2020_hdr`（线性 `RGBA16F` 直通）下回读像素，断言笔触中心保持 `> 1.0` HDR 浮点高光且笔触轮廓外产生平滑非零 Bloom 光晕扩散！
4. **场景 4（Milestone 4 多输出端口 `outputs = ["final", "mask"]` 单次求值 + 零拷贝 `MaskApplyOp` 跨轨联动）**：
   - 子用例 4A（抠像分路滤镜）：下层色块/视频轨挂载 2 出口 `inline_effect` 滤镜（Pass 1 用 Skia `canvas.render` 或 GLSL 抽出动态几何圆形遮罩写入 `"rt_mask"`，`exports = { final = "input_a", mask = "rt_mask" }`），上层高亮调色轨通过 `matte: { "from_effect": "fx_matte_1", "port": "mask", "mode": "alpha" }` 消费 `port 1`；断言合成画面圆内与圆外像素严格符合分路抠像预期，且 `dump_plan()` 中 `fx_matte_1` 仅出现 1 个节点被 `:0` 与 `:1` 同时引用；
   - 子用例 4B（双出口矢量贴纸生成器）：`guide: false` 贴纸轨既作为主画面输出带描边的 UI 徽章（`port 0 "final"`），又旁路输出实心内部遮罩（`port 1 "mask"`）供另一条轨道做局部遮罩合成。

### 3.2 新增展示草稿与文档同步

1. **新增 `tests/data/drafts/30-preview-generator-lua-vector-multi-outlet-720p.json`**：
   - 720p 自包含展示草稿（仅依赖仓库既有 `tests/data/` 测试视频与内联 `inline_effect` / `svg`，零新增二进制大文件），同屏串联展示：声明式 `trim` SVG 贴纸、`canvas.render` + SkSL 程序化画笔 + HDR Bloom 动态指引卡、结构化 JSON 动态数据图表以及 `outputs: ["final", "mask"]` 跨轨动态蒙版联动；在测试中验证 `yacut validate` 与多时间点抽帧全部通过。
2. **同步更新核心文档**：
   - `docs/draft_v1_schema_guide.md`：补充 L3 `"kind": "inline_effect"` & `"kind": "vector"`（内联 `"svg"`）、L2 `"type": "generator"` & 多端口 `matte`（`from_effect` / 命名 `port`）、L1 `sizing_mode` / `vector_style` / `clips.<id>.args`（含 `"type": "json"`）完整示例与字段速查表；
   - `docs/effect_package_design.md`：补充 `outputs[]` / `exports{}` 多输出端口规范、`view_box`、`PassKind::vector_canvas` 混排模型以及 Lua 5.4 `svg.*` / `canvas.*`（含 `canvas.shader` SkSL、`canvas.noise` 噪波与 HDR 渐变画笔）/ `anim.*` / `text.*` 四大模块参考手册。

---

## 4. 分步执行与验收清单

1. **Step 1**：在 `ops/transition_op.cpp` 与 `ops/effect_op.cpp` 完成 `execute_yafx_package_multi()`（`PassKind::vector_canvas` + 死 RT 导出保护 + `"input_a"` 零拷贝透传 + 多端口降级保护）；
2. **Step 2**：实现 `ops/generator_op.cpp`（裸/内联 SVG 视口自适应超采样 + 静态纹理缓存 + `vector_style`、Lottie GPU 直绘、`.yafx`/`inline_effect` 生成器 + `content_rect`）并接入 `render_node_evaluator.cpp` 与 `editor_bounds.cpp`；
3. **Step 3**：在 `editor.cpp` 完成 L3 `inline_effect` / `vector` 单资产 SHA-256 增量缓存与命名多端口绑定，并在 `cmd_draft.cpp` 接通 `yacut validate --json` 内联 GLSL/Lua/SVG 行级诊断；
4. **Step 4**：编写 `tests/unit/generator_multi_outlet_e2e_test.cpp` 与 `tests/data/drafts/30-preview-generator-lua-vector-multi-outlet-720p.json`，同步更新 `docs/draft_v1_schema_guide.md` 与 `docs/effect_package_design.md`；
5. **Step 5**：全量运行 `ctest --output-on-failure`（含 `yacut_unit_tests`、`yacut_cli_sdk_tests`、`yacut_engine_smoke_tests`）确保 100% 零警告、零泄漏、全绿通过，提交清晰 Commit。
