# `fframes` 考察与 YACut SVG / 2D 矢量 GPU 渲染（Skia + `.yafx` 融合架构）设计预研

> **状态**：预研完成 & 上层架构方案定稿（2026-12-30）  
> **关联文档**：[motion_graphics_and_remotion_research.md](./motion_graphics_and_remotion_research.md) · [effect_package_design.md](./effect_package_design.md) · [draft_v1_design.md](./draft_v1_design.md) · [render_plan_architecture.md](./render_plan_architecture.md) · [apple_metal_design.md](./apple_metal_design.md) · [vulkan_design.md](./vulkan_design.md) · [subtitle_and_font_design.md](./subtitle_and_font_design.md) · [next_priorities.md](./next_priorities.md)

---

## 1. 考察背景与核心结论

**考察目标**：
1. 深入拆解 Rust 程序化视频框架 **`fframes`**（`dmtrKovalenko/fframes`）的高性能 SVG GPU 渲染与 AI Agent 代码动效机制；
2. 对照 YACut 现有六端渲染管线，规划在 YACut 中提供**分辨率无关的 SVG / 2D 矢量 GPU 绘图与动态轨道贴纸 / Clip 对象**的技术路线；
3. 专项评估 **引入裁剪版 Google Skia 彻底替代现有内置 ThorVG（v1.0.0 CPU `sw_engine`）** 的可行性、红利、工程代价与边界。

**核心结论**：

1. **`fframes` 的性能本质是「纯函数帧求值 + 静态子树哈希缓存 + Skia GPU 后端 + 内嵌 Shader 层」**：其时间模型与 YACut 现有的每帧无状态 `RenderPlan` + Lua 5.4 纯函数沙箱高度同构，无需引入重型浏览器（Chromium）即可达成高吞吐程序化矢量动效。
2. **YACut 当前的矢量短板在于“仅停留在资产解码层的 CPU 8-bit 软光栅”**：内置 ThorVG 目前仅启用 `sw_engine`，静态 SVG 按一次性位图加载（轨道 `scale` 放大必糊、缺贴纸 `native_size` 紧凑定位），动态 Lottie 每帧走 CPU 光栅化 + 显存上传（受限于 8-bit sRGB，无法直出线性 `RGBA16F` HDR），且未向草稿与 Lua 沙箱开放动态 SVG / 2D 矢量绘制能力。
3. **裁剪版 Skia 在功能上可 100% 替代 ThorVG，且可零拷贝挂载至现有 Metal / Vulkan HAL**：
   - 全仓 ThorVG 实际仅耦合 **3 个源文件（不足 300 行胶水代码）**，分别对应静态 SVG、Lottie 动画与彩色矢量 Emoji（`COLRv0/v1`），Skia 均有原生或更完整的模块（`SkSVGDOM`、`Skottie`、FreeType `COLRv1`）覆盖；
   - Skia Ganesh 支持直接包装 YACut 现有的 `MTLDevice`/`MTLCommandQueue` 与 `VkDevice`/`VkQueue`，通过 `SkSurfaces::WrapBackendTexture` 直接向池化的 `RGBA16F` `hal::GpuTexture` 零拷贝绘制；
   - 主要工程代价是 **单架构二进制净增约 4–6.5 MB（极致 `args.gn` 裁剪 + LTO Dead-Strip 后）** 以及 **需要独立维护六端 `gn + ninja` 预编译静态库 CI（`yacut-skia-prebuilt`）**。在可接受该体积与预编译模式的前提下，引入 Skia 的长期研发杠杆远高于在 Metal/Vulkan 双端自研完整 2D GPU 矢量光栅器。

---

## 2. `fframes` 核心架构深度拆解

`fframes` 之所以能脱离 Headless Chrome / Remotion 实现数量级的渲染提速，核心依赖以下四层协同设计：

### 2.1 每帧纯函数声明模型（`Video::render_frame -> Svgr`）
- 视频由实现 `Video` Trait 的纯函数定义：给定当前帧索引/时间戳 `Frame` 与只读上下文 `FFramesContext`，`render_frame()` 返回当帧的完整 SVG 场景树 `Svgr`（通常由 `svgr!` 宏内联 SVG 标签与动态表达式构造）。
- **确定性红线**：禁止任何跨帧可变状态或隐式 I/O，任意帧 `f(frame)` 可独立求值，从而天然支持无锁多线程分段渲染与任意时刻精准预览跳转（与 YACut `RenderPlan` 及 `LuaEffectParamEvaluator` 每次注入全新 `_ENV` 的设计原则完全一致）。

### 2.2 精简矢量树（`usvgr::Tree`）与子树静态哈希缓存
- **去 DOM 包袱**：不运行浏览器 HTML/CSS Flexbox 布局引擎，而是将 SVG 树直接规范化为精简渲染树 `usvgr::Tree`（Group / Path / Stroke & Dash / Linear & Radial Gradient / ClipPath / Mask / Image / Text）。
- **静态子树缓存（Subtree Hash Caching）**：开启 `compile-time-svgtree` 后，不含动态插值 `{}` 的静态 SVG 子树在编译期生成确定性哈希。渲染后端据此将不变的背景、Logo、坐标轴、装饰框缓存为已录制的 `SkPicture` 或 GPU 离屏纹理跨帧复用，仅重绘发生属性变化的动态子树。*(注：若父节点存在影响继承渲染态的动态属性，则向下使能重绘。)*

### 2.3 双渲染后端与 Skia GPU 直出（`fframes_skia_renderer`）
- **CPU 后端**：基于 `tiny-skia` 按帧区间分片多核并行软光栅。
- **GPU 后端（`fframes_skia_renderer`）**：底层绑定完整的 **Google Skia**（Metal / Vulkan），直接在 GPU Surface 上遍历矢量树完成硬件 Tessellation / MSAA 抗锯齿绘制，1080p/4K 复杂矢量场景较 CPU 路径普遍快一个数量级。
- **SVG 与 GPU Shader 无缝混排**：提供 `fframes::Shader`（支持 SkSL 与 Shadertoy GLSL），允许将自定义 GPU 着色器作为节点直接嵌入 SVG 树内，自动继承外层 SVG 的矩阵变换、`opacity`、`clipPath` 与 `mask`，全程像素不离开 GPU 显存。

### 2.4 面向 AI Agent 的无头诊断工作流
- 配套提供帧条带抽检、元素边界 ID 叠层（`frame --ids`）、洋葱皮运动轨迹合成（`onion`）与指定时刻混音快照（`audio at`）等 CLI 诊断工具（YACut 已在 [next_priorities.md](./next_priorities.md) `P1-3`、`P1-7` 与 `P2` 中吸收对标相应诊断思路）。

---

## 3. YACut 现状清点与能力差距

### 3.1 全仓 ThorVG 现有耦合点盘点

YACut 当前在 [`third_party/thorvg/`](../third_party/thorvg/CMakeLists.txt) 中内置了 MIT 许可的 **ThorVG v1.0.0**（仅编译 `sw_engine` 软件光栅器 + `svg`/`lottie`/`png`/`jpg`/`raw` 加载器，共 48 个 `.cpp` 文件）。经全仓检索，实际调用点仅 **3 处**：

| # | 模块与源文件 | 当前职责 | 渲染路径与局限 |
| :---: | :--- | :--- | :--- |
| 1 | **静态 SVG 解码**<br>[`src/yacut/pipeline/svg_image_decoder.cpp`](../src/yacut/pipeline/svg_image_decoder.cpp) | 实现 `hal::IImageDecoder`，供 `ImageLoadOp` 加载 `.svg` 素材 | `tvg::Picture` + `tvg::SwCanvas` 按固有尺寸（封顶 8192，`ImageLoadOp` 传 4096）**一次性 CPU 软光栅为 Straight-Alpha `BGRA8`** 存入 `OpContext::image_cache_` |
| 2 | **Lottie 动画解码**<br>[`src/yacut/pipeline/lottie_decoder.cpp`](../src/yacut/pipeline/lottie_decoder.cpp) | 实现 `LottieAnimationDecoder` 与静帧 `LottieImageDecoder`，驱动 `.json`/`.lot` 动画片段 | 每帧加锁调用 `animation->frame(f)` + `tvg::SwCanvas` **CPU 软光栅输出 `BGRA8` 字节缓冲**，再逐帧上传 GPU 经 `ColorNormalizeOp` 转入工作空间 |
| 3 | **彩色字形光栅化**<br>[`src/yacut/text/glyph_raster_cache.cpp`](../src/yacut/text/glyph_raster_cache.cpp) | `rasterize_colr_thorvg()` 为带 `COLR/CPAL` 表的彩色字体（Emoji）做单字形光栅化 | 提取 FreeType 轮廓喂给 `tvg::Shape` + `tvg::SwCanvas`；目前对 `COLRv1` 仅实现了最简 `FT_COLR_PAINTFORMAT_GLYPH` 分支，尚未覆盖复杂渐变/混合变换树 |

### 3.2 对标“SVG GPU 绘图 + 轨道贴纸 Clip”的三大核心缺口

1. **分辨率相关性与贴纸几何语义缺失**：
   - `.svg` 目前被当作普通静态位图（`ClipKind::image`）处理：默认 `LayerSizingMode::fit_canvas` 铺满画布而非贴纸直觉的 `native_size` 居中放置；当片段施加 `scale: 0.5 -> 4.0` 推镜放大关键帧时，GPU 仅对初次解码的位图做双线性拉伸，边缘严重模糊；且缺少类似 `TextRenderOp` 的紧凑非透明包围盒 `content_rect`，影响画布 `hit_test` 精准拾取。
2. **动态矢量 CPU 光栅化与 8-bit 色彩瓶颈**：
   - 动态矢量每帧在 CPU 上做覆盖率光栅化再走总线/统一内存上传纹理，多贴纸同屏或 4K 分辨率下挤占 CPU 软解预算；且 `tvg::SwCanvas` 固定输出 8-bit sRGB，无法直接利用 YACut 桌面/高端移动端的 **`RGBA16F` 线性浮点 HDR 工作空间**（无法绘制 `> 1.0` 超白 HDR 霓虹描边与广色域渐变）。
3. **缺少动态 SVG 属性控制与程序化 2D 矢量绘图入口**：
   - 草稿层不支持通过 `AnimTrack` 关键帧驱动外部 `.svg` 描边生长（`trim_path` / `stroke-dashoffset`）或按节点 `#id` 动态改色/变形；
   - `.yafx` 虽已预留 `EffectKind::generator`（[`effect_manifest.hpp`](../src/yacut/effect/effect_manifest.hpp)）与 Lua 5.4 纯函数沙箱，但 Lua 目前仅能输出 Fragment Shader `PassDispatch`，尚不能发起 GPU 2D 矢量画布绘制。

---

## 4. 底层引擎选型评估：保留 ThorVG vs 引入裁剪版 Skia 替代 ThorVG

### 4.1 三条底层 GPU 矢量路线横向对比

| 评估维度 | 路线 A：引入裁剪版 Skia 彻底替代 ThorVG | 路线 B：保留 ThorVG v1.0 + 在现有 HAL 自研 `IVectorRenderer` | 路线 C：启用 ThorVG `wg_engine`（依赖 `Dawn` / `wgpu-native`）或 Rust `Vello` |
| :--- | :--- | :--- | :--- |
| **二进制体积净增** | **约 +4.0 ~ 6.5 MB**（极致 `args.gn` 裁剪 + LTO Dead-Strip，同时移除 ThorVG `-0.2 MB`） | **约 +0.15 ~ 0.3 MB**（仅新增 C++ 几何三角化与少量内置 MSL/SPIR-V 着色器） | **+15 ~ 30 MB+**（引入完整 WebGPU 原生运行时或 Rust 跨端工具链） |
| **构建与六端集成** | Skia 不支持 CMake，需建立独立 **`yacut-skia-prebuilt`** CI 产出六端静态库（类似 `ffmpeg-android`） | **100% 纯 CMake 源码直编**，六端（macOS/iOS/Win/Linux/Android/OHOS）零外部预编译，ASan/Fuzzer 全穿透 | 六端交叉编译（尤其 iOS / Android 16KB page / OHOS）与符号隔离极重 |
| **现有 GPU 上下文复用** | **原生零拷贝共享**：`GrDirectContexts::MakeMetal` / `MakeVulkan` 直接复用现有 Device & Queue，`WrapBackendTexture` 直画池化 `RGBA16F` 纹理 | **100% 原生**：直接基于 `MetalGpuContext` / `VulkanGpuContext` 提交 Stencil-Cover + 4x MSAA Pass | 差：`wgpu` 倾向自建或独占底层状态机，与现有 `VulkanRenderer` 纹理池互导繁琐 |
| **矢量画质与长尾兼容** | **工业天花板级**：覆盖复杂自交曲线、全套 Join/Cap/Dash、锥形/扫描渐变、嵌套 Clip/Mask、抗锯齿与二十年移动 GPU 驱动绕坑 | 中等：Stencil-Cover + MSAA 可覆盖 90%+ 常规图形，但复杂描边接头、虚线端点、渐变与移动驱动边缘 Bug 自研维护成本高 | 良~优，但受限于重型中间层 |
| **高阶能力杠杆** | **极高**：一步获得 `SkCanvas` 完整 2D API、`SkPicture` 子树缓存、`SkPathMeasure` 路径跟随、GPU Blur/DropShadow/Backdrop 毛玻璃、`SkRuntimeEffect` (SkSL) 及完整 `COLRv1` Emoji | 仅解决基础路径填充/描边，圆角阴影、路径几何测量、复杂文字/UI 卡片均需逐项手写 | 仅限矢量光栅化，无额外生态杠杆 |
| **开源与商用许可** | **BSD-3-Clause**（`expat` 为 MIT），完全满足 `AGPL-3.0-or-later OR Commercial` 双许可 | **MIT**，完全满足双许可 | Apache-2.0 / MIT |

### 4.2 引入 Skia 替代 ThorVG 的关键工程细节与避坑方案

若选定 **路线 A（引入裁剪版 Skia 替代 ThorVG）**，实施层面需严格把控以下 4 项工程边界：

1. **极致瘦身的 `args.gn` 裁剪基线（守住 ~5 MB 体积预算）**
   - **仅开启**：`is_official_build=true`、`skia_enable_ganesh=true`、按平台二选一开启 `skia_use_metal=true`（macOS/iOS）或 `skia_use_vulkan=true`（Windows/Linux/Android/OHOS）、`skia_enable_svg=true`（含 `skia_use_expat=true`）、`skia_enable_skottie=true`、`skia_use_zlib=true`；
   - **复用主仓已有库**：FreeType 与 HarfBuzz 指向或对齐 YACut 已内置版本（避免重复打包两份字体引擎与符号冲突）；
   - **强制关闭**：`skia_use_pdf=false`、`skia_use_icu=false`（Bidi 与断行已由 YACut 轻量 `sheenbidi` + `libunibreak` 承担）、`skia_use_gl=false`、`skia_use_dawn=false`、`skia_use_libpng_*/libjpeg_*/webp=false`（位图解码走 YACut 现有 `IImageDecoder` 注入）、`skia_enable_skparagraph=false`；开启 LTO 与 `-dead_strip` / `--gc-sections`。

2. **六端预编译静态库（`yacut-skia-prebuilt`）与 ABI 对齐**
   - 按 `(os, arch, toolchain/crt)` 产出版本化预编译包（macOS `arm64/x86_64`、iOS `arm64` + Simulator `arm64/x86_64`、Windows MSVC `MD` / MinGW、Linux `x86_64/arm64`、Android `arm64-v8a` NDK r28、OHOS `arm64-v8a`）；
   - **ASan / Debug 构建隔离**：Windows MSVC 开启 ASan 或 `Debug (/MDd)` 时 STL 容器二进制布局不同。对内通过一层薄 C/Pimpl 边界 `yacut::hal::SkiaVectorEngine` 封装 Skia 头文件（核心引擎与公开头零 `<include/core/Sk*.h>` 暴露），既加快主仓增量编译，又彻底规避跨库 STL ABI 冲突。

3. **`SkSVGDOM` 的 CSS `<style>` 补齐策略**
   - 行业实践表明（包括 `fframes` 采用 `usvgr + Skia` 而非裸用 `SkSVGDOM`），Skia 的 `SkSVGDOM` 在 `SkCanvas` 渲染端极强，但对 `<style>.cls { fill: ... }</style>` 块级 CSS 类选择器的解析覆盖较浅。
   - **轻量解法**：在 YACut 的 SVG 加载入口内置一层百余行纯 C++ **SVG `<style>` 属性内联预展开器**（将基础 `.class` / `#id` / `tag` 样式规则拍平为节点 presentation attributes，并建立 `#id` 索引表以支持草稿参数动态覆写），无需额外引入重型第三方 DOM 库即可兼容主流设计软件（Figma / Illustrator）导出的 SVG 与 AI 手写 SVG。

4. **共享 GPU Context 状态机桥接（`SkiaGpuBridge`）**
   - **线程亲和**：`GrDirectContext` 非线程安全，严格绑定在 `IGpuContext::executor()` 单线程 `SerialExecutor` 上调用，与 `MetalRenderer` / `VulkanRenderer` 天然零锁串行；
   - **Vulkan 布局与动态加载兼容**：通过 `GrVkBackendContext::fGetProc` 对接 YACut `vulkan_loader` 动态函数表；在 `SkSurfaces::WrapBackendTexture` 前后通过 `GrBackendSurfaceMutableState` 显式对齐 `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL` 与下游采样所需的 `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`；
   - **生命周期与移动端挂起联动**：在 `IRenderer::trim_caches()`、`reset_pools()` 以及 `IosVideoSurface` 退后台门控（防后台提交 Metal 触发 `SIGKILL`）时，同步执行 `grContext->flushAndSubmit()` 门控与 `grContext->freeGpuResources()`。

---

## 5. 三层正交渲染图架构与多输出端口（Multi-Outlet）模型

确立“以裁剪版 Skia 彻底替代 ThorVG 作为统一 GPU 2D 矢量与画布底座”后，首要是理清 **`EffectKind`、`RenderPlan` 算子（`RenderOp`）与 `.yafx` 内部渲染步骤（`Pass`）** 三者的正交边界。

### 5.1 `EffectKind` 三分语义与 `RenderPlan` / `.yafx Pass` 的两层解耦

在 [`effect_manifest.hpp`](../src/yacut/effect/effect_manifest.hpp) 中，`EffectKind` 严格按 **“上游视频输入路数（Arity）与时间轴挂载角色”** 三分：

| `EffectKind` | 视频输入路数 | 时间轴挂载角色 | 对应 `RenderPlan` 算子 | 当前落地状态 |
| :--- | :---: | :--- | :--- | :--- |
| **`generator`** | **0 路输入** | **独立画面生成源（轨道 `"type": "generator"` Clip）**：不消费上游视频帧，统揽纯 GLSL 程序化画面、Lua `svg.*`/`canvas.*` 动态动效及视口自适应 `.svg`/`.lot` 矢量贴纸 | **`GeneratorOp`**（新增，与 `TextRenderOp` 同级） | Manifest 已定义，待接通 0 输入源算子路径 |
| **`filter`** | **1 路输入 (`input_a`)** | **片段修饰滤镜 / 调节层**：挂在 `clip.effects[]` 或调节层加工上游纹理 | **`EffectOp`** | ✅ 已通过 `execute_yafx_package()` 落地 |
| **`transition`** | **2 路输入 (`input_a`, `input_b`)** | **剪辑点交叠转场**：挂在 `track.transitions[]` 混合相邻镜头 | **`TransitionOp`** | ✅ 已通过 `execute_yafx_package()` 落地 |

**核心架构决策：在 `.yafx` 执行内核中 Skia 是与 `ShaderPass` 平级的 0 纹理输入 `CanvasPass`，而在轨道与 `RenderPlan` 层统一收敛为 `"type": "generator"` + `GeneratorOp`（与 `EffectKind::generator` 概念 1:1 对齐）**：

1. **为什么轨道 Clip 统一命名为 `"type": "generator"`（而非 `"vector"`）**：
   - 纯 GLSL 像素级程序化生成器（星空、流体背景、网格、噪波雾）并非矢量图形，叫 `"vector"` 语义失真；而反过来，SVG、Lottie 与 Lua 2D 画布动效本质上全都是**无需解码媒体流、由引擎按当帧时间与视口分辨率实时生成的画面源（Generated Source）**；
   - 统一为 `"type": "generator"`（底层算子 `GeneratorOp`）后，草稿 `Clip.type`、`RenderPlan` 算子与 `.yafx` `EffectKind::generator` 三层术语完全统一（既有草稿中挂在 `"image"` / `"video"` 上的静态 `.svg` / Lottie 保持 100% 向后兼容）；
   - **智能默认尺寸策略**：当绑定的资产带有固有设计尺寸（SVG `viewBox`、Lottie 宽高、或 Generator 显式声明 `view_box: [w, h]`）时，默认按 `LayerSizingMode::native_size` 居中贴纸语义放置并随 `transform.scale` 动态超采样；当绑定无 `view_box` 的全屏 Shader 生成器时，默认按 `(canvas_width, canvas_height)` 铺满画布（L1 均可显式覆写 `sizing_mode`）。
2. **为什么必须在 `.yafx` 内部将 Skia 做成 `Pass`（`PassKind::vector_canvas`），且严守“0 上游 GPU 纹理输入”极简边界**：
   - `execute_yafx_package()`（[`transition_op.cpp`](../src/yacut/editor/ops/transition_op.cpp)）分为 **阶段一（CPU 跑 Lua 一次性产出 `EffectEvalPlan` 并录制 `SkPicture`）** 与 **阶段二（GPU 逐 Pass 分配 `"rt_*"` 纹理并执行）**；
   - 严守 **`PassKind::vector_canvas` 仅产出 `"rt_*"` `RGBA16F` 纹理、不反向借用前置 Pass 未生成的 GPU 纹理**，彻底消灭跨阶段延迟录制与 Metal/Vulkan 反向纹理包装的脏代码，同时让 `generator`、`filter`、`transition` 三类包都能顺畅执行 `VectorPass -> ShaderPass`（及 `ShaderPass(rt_blur) + VectorPass(rt_mask/rt_fg) -> ShaderPass(mix)` 毛玻璃合成）；局部跟随笔触方向的特效画笔则直接由已编入 `libyacut_skia.a` 的 **`SkPaint` 内置程序化着色器（`SkRuntimeEffect` SkSL + `SkPerlinNoiseShader`）** 在阶段一纯 CPU 原生录制完成。
3. **为什么在 `RenderPlan` 层必须独立 0 输入源算子 `GeneratorOp`（而非硬塞进 `EffectOp`）**：
   - `EffectOp` 是纯粹的 `1-in-1-out` 修饰节点（分辨率继承自 `inputs[0]`、异常时透传 `inputs[0]`、无片段几何身份）；
   - `GeneratorOp` 作为 **0 输入叶子源节点**（与 `TextRenderOp`、`ImageLoadOp`、`ClipDecodeOp` 同族），独立承担三大源节点职责：
     1. **视口自适应物理分辨率计算（`raster_scale`）**：根据固有 `view_box` × 本帧 Clip `transform.scale` 动态决定 GPU `SkSurface` / 生成器像素尺寸，保证贴纸推镜放大 10 倍依然刀锋锐利；
     2. **紧凑非空包围盒汇报（`content_rect`）**：对齐 `TextRenderOp`，将紧凑外框写回 `OpContext`，支撑 `CompositorOp` `native_size` 中心锚点补偿、Review Deck 画布 `hit_test` 拾取与 `inspect-video --show-bounds`；
     3. **统一承接外部 `.svg` / `.lot` 与 `.yafx` / 裸目录 `generator`**：外部 SVG/Lottie 无需强套 `.yafx` 外壳即可直调 `hal::IVectorRenderer`（配合静态哈希 GPU 纹理缓存），产出纹理后下游仍可串联 `0..N` 个 `EffectOp`（`clip.effects[]`）或直接放入 `guide: true` 轨道充当 `MaskApplyOp` 的程序化动态蒙版源。

```text
【第 1 层：RenderPlan 算子图（按拓扑输入路数与几何职责正交划分）】
  ┌─ 0 输入源节点 ──▶ GeneratorOp   (承接 Clip.type == "generator"，与 TextRenderOp 同级)
  │                     ├─ 绑外部 .svg / .lot ─────────────▶ 直调 HAL IVectorRenderer (+ 哈希纹理缓存)
  │                     └─ 绑 EffectKind::generator ───────▶ 调 execute_yafx_package(0 in, GLSL / Vector / 混合)
  │                        (产出纹理后，下游可继续串 0..N 个 EffectOp → MaskApplyOp / CompositorOp)
  ├─ 1 输入修饰节点 ─▶ EffectOp      (EffectKind::filter)     ─▶ 调 execute_yafx_package(1 in)
  └─ 2 输入转场节点 ─▶ TransitionOp  (EffectKind::transition) ─▶ 调 execute_yafx_package(2 in)

【第 2 层：.yafx 多 Pass 执行内核（execute_yafx_package + Lua 5.4 纯函数求值）】
  EffectEvalPlan.passes[] 支持两种原生 Pass 自由混排、共享池化 "rt_*" RGBA16F 纹理：
  ├─ PassKind::custom_shader  ──▶ 调 hal::ICustomShaderRenderer (GLSL / SPIR-V / MSL，可采样前置 rt_*)
  └─ PassKind::vector_canvas  ──▶ 调 hal::IVectorRenderer       (0 纹理输入纯生成：SkPicture + 内置 SkSL/Noise 画笔)

【第 3 层：HAL 硬件渲染层（共享同一 MetalGpuContext / VulkanGpuContext 与纹理池）】
  ├─ ICustomShaderRenderer  (全屏片段着色器 Pass)
  └─ IVectorRenderer        (Skia Ganesh WrapBackendTexture 直画 RGBA16F + CPU Raster 兜底)
```

- **多线程并发红利（CPU 并行录 `SkPicture` + GPU 单线程零锁回放）**：
  - Lua `eval()` 求值与 `SkPictureRecorder` 指令录制是 **100% 纯 CPU 无锁内存操作**；当同屏多轨存在多个动态矢量贴纸时，`execute_render_plan` 的 `when_all` 可在通用 CPU 线程池并发完成所有 Lua 求值与 `sk_sp<SkPicture>` 录制，最后仅在单线程 `IGpuContext::executor()` 上串行提交 GPU 绘制，既严守 Skia `GrDirectContext` 单线程亲和契约，又避免复杂脚本阻塞 GPU 提交队列。

### 5.2 正交多输出端口（Multi-Outlet `outputs[]`，支撑 Matting 原图 + Mask 分路）

针对抠像（AI 人像抠像 / 绿幕 Chroma Key，“一路输出原图或前景，一路旁路输出 Mask”）以及双输出矢量贴纸（“一路输出带高光描边的 UI 贴纸，一路输出内部实心几何 Mask 供下层局部调色”）：

- **底层现状**：`RenderPlan` IR（[`render_plan.hpp:208`](../src/yacut/core/runtime/render_plan.hpp#L208) `ClipEffectSpec::output_count`、`PortRef{node, port}`）与协程执行器（[`render_plan_executor.hpp:35`](../src/yacut/core/runtime/render_plan_executor.hpp#L35) `NodeOutputs::ports[]` + `NodeEvalSlot` 帧内 `O(1)` 共享槽）**已原生实装多端口输出与单次求值零拷贝扇出**；仅 `.yafx` Manifest 与 `execute_yafx_package()` 目前限死单出口 `"final"`。
- **正交扩展方案（不新增碎片化的 `EffectKind::matting`）**：
  1. **保持 `EffectKind = { generator, filter, transition }` 三分不变**，将输出端口声明 `"outputs": ["final", "mask", ...]` 作为所有 `EffectKind`（及外部 `plugin:*`）通用的正交属性（省略时默认单输出 `["final"]`，100% 向下兼容既有包）。
  2. **Lua `exports` 端口映射与原图零拷贝透传**：
     ```lua
     return {
       passes = {
         -- Pass 1: 计算精细遮罩写入 rt_mask（可为 Shader Pass，亦可为 Skia 动态矢量 Pass）
         { shader = "extract_matte", inputs = { "input_a" }, output = "rt_mask", uniforms = {...} }
       },
       -- 多输出端口绑定：port 0 ("final") 直接零拷贝透传上游 input_a（FrameRef 引用计数 +1，零显存拷贝），
       -- port 1 ("mask") 旁路输出 rt_mask 供跨轨遮罩或下游局部特效消费！
       exports = {
         final = "input_a",
         mask  = "rt_mask"
       }
     }
     ```
  3. **草稿引用与 `PlanCompiler` 帧内 `NodeId` 记忆化（必补编译钩子）**：
     - 主视频链默认消费 `port 0 ("final")`；跨轨蒙版（`MaskApplyOp`）或局部滤镜通过 `{ "from_effect": "matte_1", "port": "mask" }` 精确指向对应端口；
     - **编译期关键约束**：当前 [`render_plan.cpp:657`](../src/yacut/core/runtime/render_plan.cpp#L657) 的 `matte_source_track` 预留分支二次调用了 `compile_track()`，会分配新 `NodeId` 导致重复执行。接入多输出引用时，必须在 `PlanCompiler` 内维护帧级 `effect_instance_id -> NodeId`（及 `track_id -> TrackCompiled`）记忆化表，确保所有下游端口引用严格收敛至**同一个 `NodeId`**，从而激活 `NodeEvalSlot`“单帧只解码/抠像 1 次，多路 `FrameRef` 零拷贝共享”。

---

## 6. AI Agent 编程模型：面向 `fframes` / `Remotion` / 标准 SVG 零摩擦对齐的双模 Lua 5.4 DSL

遵循 **免外部编译器（Zero-Toolchain，六端含移动端即写即跑）**、**100% 每帧纯函数无状态（`f(sys, params) -> VectorScene / EffectEvalPlan`）** 与 **去底层库名化（不向脚本暴露 `sk.*` 等 C++ 第三方库缩写）** 三条原则，在内置 Lua 5.4.7 沙箱（[`lua_effect_evaluator.hpp`](../src/yacut/effect/lua_effect_evaluator.hpp)）中注入 **`svg.*`、`canvas.*`、`anim.*`、`text.*` 四大只读原生模块**——将 `fframes` 的声明式 SVG 树（`svgr!`）与命令式几何画布合二为一，使熟悉 `fframes`、`Remotion` 或标准 Web SVG/Canvas 的大模型均可一次写通：

### 6.1 与 `fframes` / `Remotion` / W3C SVG 词汇对齐的四大核心模块

| Lua 沙箱模块 | 对标原语（`fframes` / `Remotion` / Web） | 核心职责与防踩坑设计 |
| :--- | :--- | :--- |
| **`svg.*`**<br>声明式动态 SVG 树 | `fframes::svgr!(<svg>...</svg>)`<br>`compile-time-svgtree` | - **`svg.render(xml_str)`**（同时支持 `eval()` 直接返回 `<svg ...>...</svg>` 字符串简写）：底层直走 `SvgDocument::parse`（含 `<style>` CSS 选择器预展开）+ `IVectorRenderer` GPU 光栅化，100% 复用大模型最精通的标准 SVG 标签与属性；<br>- **`svg.escape(str)`**：安全转义动态业务文本中的 `& < > " '`，防止拼串破坏 XML；<br>- **`svg.cache(key, xml_str)`**：对标 `fframes` 静态子树哈希缓存，不变的背景装饰框/Logo 首帧解析一次跨帧复用。 |
| **`canvas.*`**<br>命令式 2D 几何画布 & **内置程序化特效画笔** | HTML5 Canvas2D / Skia `SkCanvas`<br>`SkRuntimeEffect` (SkSL) & `feTurbulence` | 补齐纯拼 SVG 字符串难以表达的动态几何查询、大批量循环绘制与**局部跟随特效笔触**（底层无锁录制 `VectorScene` / `SkPicture`）：<br>- **`canvas.render(function(c) ... end)`**：提供 `c:draw_rect`、`c:draw_rrect`、`c:draw_circle`、`c:draw_line`、`c:draw_path`、`c:draw_text`、`c:draw_svg`、`c:with_transform`、`c:with_clip`；<br>- **无状态样式表双命名兼容**：画笔 Table **原生兼容 W3C 标准 SVG 属性名**（`fill`、`stroke`、`stroke_width`、`stroke_linecap`、`stroke_linejoin`、`stroke_dasharray`、`stroke_dashoffset`、`opacity`、`fill_opacity`、`stroke_opacity`）及简写别名（`cap`、`join`、`dash`、`trim = {start, end}`、`shader`、`blur`、`shadow`、`blend`）；<br>- **🌟 一等公民内置程序化特效画笔（0 额外体积，直通 `libyacut_skia.a` 已内置能力，并向 AI Skill 重点暴露）**：<br>  1. **`canvas.shader(sksl_code, uniforms, children)`**：基于 `SkRuntimeEffect::MakeForShader`（按源码 SHA-256 缓存编译 + 按名自动反射打包 Uniform + 支持嵌套子画笔），阶段一纯 CPU 录进 `SkPicture`，纹路自动跟随每笔 `with_transform` 局部旋转缩放，且多笔自交叠压天然保留前后遮挡层次；<br>  2. **`canvas.noise({ kind = "fractal" | "turbulence", freq_x, freq_y, octaves, seed, tile_size })`**：基于 `SkShaders::MakeFractalNoise / MakeTurbulence`，一行生成粉笔颗粒、云雾、水墨纸纹程序化画笔；<br>  3. **`canvas.linear_gradient` / `radial_gradient` / `sweep_gradient`**：线性、径向与锥形扫描渐变画笔（均支持 `> 1.0` 线性浮点 HDR 颜色节点）；<br>- **`canvas.path("M 36 210 C ...")` + `path:pos_tan(p)`**：直调 `SkParsePath::FromSVGString` 与 `SkPathMeasure`，一行代码取得曲线 `p ∈ [0, 1]` 处的精确 `(x, y, deg)` 切线角度；<br>- **`canvas.cache(key, w, h, fn)`**：不变的坐标轴/网格底纹首帧录制为静态子图，后续帧零重算复用。 |
| **`anim.*`**<br>纯函数确定性动效数学 | `fframes::timeline!` + `Easing::Spring`<br>`Remotion` `interpolate()` + `spring()` | 严守无跨帧可变状态铁律（任意毫秒随机 Seek 100% 确定可复现）：<br>- **`anim.timeline(t, segments)`**：逐词对齐 `fframes` 分段动画（`{ at = {t0, t1}, from = v0, to = v1, easing = ... }`）；<br>- **`anim.interpolate(t, in_range, out_range, opts)`**：100% 同名同参对齐 `Remotion` 区间映射与 `extrapolate = "clamp"`；<br>- **`anim.spring(t_sec, { mass = 1.0, stiffness = 180.0, damping = 20.0 })`**：闭式阻尼谐振子物理弹簧（同名字段对齐 `fframes` / `Remotion`，既可独立调用，也可直接作为 `timeline` / `interpolate` 的 `easing`）；<br>- **`anim.stagger(i, count, progress, overlap)`**、**`anim.ease_*` / `anim.bezier`**，以及替代被禁用 `math.random` 的带显式种子确定性噪声 **`anim.noise2d(x, y, seed)` / `anim.hash(i, seed)`**。 |
| **`text.*`**<br>排版测量与 `SkTextBlob` 绘制对齐 | `fframes` `ctx.break_lines(...)`<br>Chrome / Flutter `HarfBuzz -> SkTextBlob` | 复用 YACut 既有 HarfBuzz + `libunibreak` + `SheenBidi` + 随包 `Inter` / `Noto Sans SC` 字体栈（零新增体积、省去 25 MB `ICU`），并与 `c:draw_text()` 共享同一份塑形结果：<br>- **`text.measure(str, style)`** & **`text.break_lines(str, max_width, style)`**：调用 `yacut::text::layout_text()` 完成多语种逐字 Fallback、Kerning、可变字体轴、RTL Bidi 与自动折行，产出精确像素宽高与 `(FontFace, glyph_id, x, y)` 序列；<br>- **`c:draw_text()` 零误差 GPU 直绘**：直接将同一份 `glyph_id[]` 与 `(x, y)[]` 喂入 Skia 内置 `SkTextBlobBuilder::allocRunPos()` + `SkCanvas::drawTextBlob()`，既保证测量与绘制 **100% 零像素偏差**，又无需手转轮廓即可直接吃满 Skia GPU Glyph Atlas 图集与矢量路径抗锯齿加速。 |

### 6.2 双模编写样板对比

#### 模式 A：`fframes` 声明式 SVG 树风格（`anim.timeline` + `text.break_lines` + `svg.render`）

熟悉 `fframes` `svgr!` 或 React SVG 的 AI 可直接按标准 SVG 心智编写，且免去 Rust 生命周期与编译等待：

```lua
function eval(sys, p)
  local t = sys.time_sec
  local x = anim.timeline(t, {
    { at = { 0.0, 0.45 }, from = -320, to = 72, easing = anim.spring{ mass = 1, stiffness = 200, damping = 18 } },
    { at = { 2.4, 2.80 }, from = 72,   to = -320, easing = "ease_in_cubic" },
  })
  local wrapped = text.break_lines(p.title, 420, { font_size = 34, font_weight = 700 })
  local card_h = #wrapped.lines * 44 + 32

  return svg.render(string.format([[
    <svg viewBox="0 0 1280 720">
      <g transform="translate(%.2f, 520)">
        <rect width="468" height="%d" rx="16" fill="#0F172AE6" stroke="#38BDF8" stroke-width="2"/>
        <text x="24" y="46" fill="#F8FAFC" font-size="34" font-weight="700">%s</text>
      </g>
    </svg>
  ]], x, card_h, svg.escape(wrapped.lines[1].text)))
end
```

#### 模式 B：`canvas.*` 命令式几何画布风格（曲线切线跟随箭头 + 自适应弹簧胶囊标签）

需要 `SkPathMeasure` 切线跟随、Trim Paths 描边生长、数百粒子循环或与多 Pass GLSL Shader 混排时，无缝使用 `canvas.render`：

```lua
function eval(sys, p)
  local t = sys.time_sec
  local draw_p = anim.interpolate(t, { 0.0, 0.45 }, { 0.0, 1.0 }, { easing = "ease_out_cubic" })
  local pop_scale = anim.spring(math.max(0.0, t - 0.35), { mass = 1.0, stiffness = 260, damping = 15 })

  return canvas.render(function(c)
    -- 1. 用标准 SVG Path 定义弯折指引线，按 draw_p 描边生长（属性名直接兼容标准 SVG）
    local arrow_curve = canvas.path("M 36 210 C 90 90, 180 65, 290 72")
    c:draw_path(arrow_curve, {
      stroke = p.accent_color, stroke_width = 6, stroke_linecap = "round",
      trim = { 0.0, draw_p },
      shadow = { dx = 0, dy = 4, blur = 10, color = "#00000066" }
    })

    -- 2. 用 SkPathMeasure 取当前生长末端的精确坐标与切线角度，绘制箭头尖
    if draw_p > 0.02 then
      local tip_x, tip_y, tip_deg = arrow_curve:pos_tan(draw_p)
      c:with_transform({ x = tip_x, y = tip_y, rotate = tip_deg }, function()
        c:draw_path(canvas.path("M -16 -9 L 2 0 L -16 9"), {
          stroke = p.accent_color, stroke_width = 6, stroke_linecap = "round", stroke_linejoin = "round"
        })
      end)
    end

    -- 3. 先测量文字真实宽度，再以弹簧曲线弹出自适应圆角标签卡
    if pop_scale > 0.001 then
      local tm = text.measure(p.label, { font_size = 30, font_weight = 700 })
      local pad_x, pad_y = 20, 12
      local box_w, box_h = tm.width + pad_x * 2, tm.height + pad_y * 2
      c:with_transform({ x = 308, y = 72, scale = pop_scale, anchor = { 0, 0.5 } }, function()
        c:draw_rrect({ 0, -box_h * 0.5, box_w, box_h }, 14, {
          fill = "#14161CE6", stroke = p.accent_color, stroke_width = 2
        })
        c:draw_text(p.label, pad_x, tm.baseline_centered, {
          font_size = 30, font_weight = 700, fill = "#FFFFFFFF"
        })
      end)
    end
  end)
end
```

*(注：针对含复杂图表循环的 `CanvasPass`，沙箱配额可按包类别从纯 Uniform 计算的默认 `10,000` 指令 / `2 MiB` 分级放宽至如 `100,000` 指令 / `8 MiB`，依然由 `LUA_MASKCOUNT` 与自定义 `sandbox_alloc` 硬门禁兜底。)*

---

## 7. Skia 矢量动画与 `.yafx` 多 Pass 管线的深度融合潜力

当 `PassKind::vector_canvas`（**几何左脑**）与 `PassKind::custom_shader`（**光学右脑**）在同一个 `.yafx` 包内共享线性 `RGBA16F` 纹理池时，`.yafx` 从单一滤镜/转场格式升级为 **YACut 统一跨端 GPU 视觉组件标准**：

```text
                ┌─────────────── 同一份 .yafx (Lua 纯函数编排) ───────────────┐
下层视频 input_a ─▶ [Pass 1: GLSL 降采样毛玻璃模糊] ──────────────(rt_glass)──┐
                                                                              ▼
参数 / 内嵌 SVG ──▶ [Pass 2: Skia 0 输入矢量画布 (圆角遮罩 + 边框/图表/文字)]─(rt_card)─┐
                                                                                      ▼
                   [Pass 3~4: GLSL 合成毛玻璃 + HDR 霓虹辉光 / 3D 透视 / 色散] ──────▶ final
```

1. **线性 HDR 电影级矢量贴纸（`Skia rt_vec ──▶ .yafx Optical Shaders`）**：
   - 彻底消除传统 SVG / Lottie 的扁平“PPT 塑料感”：Skia 直接在 `RGBA16F` 表面用 `SkColor4f` 绘制 `> 1.0` 超白 HDR 高光描边，后接 `.yafx` 多级半分辨率物理辉光（Bloom）、火焰噪波扰动、色散或 3D 透视变换，突破笔触轮廓向外扩散出真实霓虹灯管质感。
2. **真·下层视频毛玻璃动态信息卡（`Pass 1 Blur + Pass 2 Skia ──▶ Pass 3 GLSL Composite`）**：
   - 严守 `VectorPass` 0 上游纹理输入边界：Pass 1~2 将下层视频 `input_a` 降采样高斯模糊为 `rt_glass`；Pass 3 用 Skia 绘制弹簧展开的圆角卡片遮罩/高光边框与自适应文字 `rt_card`；Pass 4 用数行 Body-Only GLSL 一步混合 `input_a`、`rt_glass` 与 `rt_card`，全程 0 CPU 回读、0 跨阶段纹理耦合。
3. **任意矢量设计驱动的高级转场与遮罩（`Skia rt_mask ──▶ .yafx Transition`）**：
   - 免去在 GLSL 中手推复杂几何 SDF：转场 Pass 1 用 Skia 绘制品牌 SVG Logo 放大穿透、几十块错峰旋转百叶窗或手绘笔刷擦除动画至 `rt_mask`，Pass 2 用十余行 Shader 以 `rt_mask` 混合 `input_a` 与 `input_b` 并附加边缘燃烧亮带。
4. **局部跟随与多笔叠压的内置程序化特效画笔（`canvas.shader` SkSL + `canvas.noise` ──▶ `SkPaint`）**：
   - 针对“多笔自交叠压需保留前后层次、且笔刷纹路需跟随单笔局部旋转缩放”的彩带/粉笔颗粒/等离子画笔场景，直接通过 Lua `canvas.shader(sksl, uniforms, children)` 与 `canvas.noise(...)` 调用 `libyacut_skia.a` 已内置的 `SkRuntimeEffect` 与 `SkPerlinNoiseShader`：阶段一纯 CPU 录制进 `SkPicture`，阶段二在 Metal / Vulkan / CPU 上沿抗锯齿笔触局部坐标系原生执行（与手段 1 的轮廓外光学 GLSL Pass 形成完美互补）。

---

## 8. 草稿交付形态（纯路径制）与 L3 / L2 / L1 严格物理归属规范

### 8.1 三档渐进交付与“裸目录热更创作 → `.yafx` 固化”闭环（统一轨道 `"type": "generator"`）

Draft v1 坚持 **100% 纯路径制（Pure Path-Based）**（不在草稿 JSON 中塞入内联 GLSL / Lua / SVG XML，保持草稿紧凑可读、零转义污染、天然友好 Git diff 与编辑器语法高亮），所有 0 输入生成源在轨道上统一使用 **`"type": "generator"`** Clip，按场景复杂度提供三档无缝体验：

1. **档位 1（零脚本声明式矢量贴纸）**：L3 `assets` 直接以相对路径引用外部 `.svg` / `.lot` 文件（`kind` 默认 `"media"`）；轨道挂 `"type": "generator"` Clip（带固有 `viewBox` / 宽高时默认 `LayerSizingMode::native_size` 居中贴纸语义并随 `scale` 自适应超采样），L1 `vector_style` 直接用关键帧驱动 `trim_start/end` 描边生长与 `#id` 改色。
2. **档位 2（开发期 / AI 现场代码创作：裸目录特效包 + 自动 `FsStamp` 热重载）**：L3 `assets` 直接指向 `resource_root` 下的**裸目录**（如 `"chart_gen": "effects/bar_chart"`，目录内含 `manifest.json` 或 `package.json` + 独立的 `.lua` / `.frag` / `.svg` 文件，支持标准 Lua 5.4 宿主表及内置程序化画笔 `canvas.shader` SkSL + `canvas.noise` Perlin + HDR 渐变）；轨道挂 `"type": "generator"` Clip，全部业务参数放 L1 供 Review Deck 毫秒热调。宿主通过 **`FsStamp -> reload_from_path() -> SHA-256`** 自动检测磁盘目录文件变动并按内容哈希增量重载，未改动组件 100% 复用已编译 PSO 与解码会话。
3. **档位 3（一键固化沉淀组件库）**：验收满意后通过 `yacut effect pack` 一键将裸目录打包为标准单文件 `.yafx` 归档包，跨草稿直接按 `path` 或逻辑 `package_id` 引用并传入不同 L1 参数复用。

### 8.2 L3 / L2 / L1 严格物理归属表（100% 单一事实源，零双入口退化）

吸取早期 `ClipKind::text` 在 L2 `clips[]` 与 L1 `params` 双处可写文案易误触发 L2 重建的经验，新引入的 `"type": "generator"` 严格实行 **物理单一归属**——凡视觉样式与业务数据 **100% 独占归入 L1 `params`**，确保 `diff_draft_level()` 与 `YACutEditor::update_params()` 永远命中最小代价快车道：

| 层级与触发代价 | 归属字段范围 | 运行期引擎动作与不变量 |
| :--- | :--- | :--- |
| **L3 重资源层**<br>(`canvas` + `assets{}`)<br>`~10–100 ms` | 纯相对 POSIX 路径 `assets.<id>.path`（默认 `kind: "media"`），统一支持：<br>1. 外部媒体与矢量文件（`.mp4` / `.png` / `.svg` / `.lot`）；<br>2. `.yafx` 归档包与开发期**裸目录特效包**（含 `manifest.json` / `package.json`，内含 `params[]`、`outputs[]`、`view_box`、`bounds_padding` 及独立 `.lua` / `.frag` / `.svg` 源码）。 | 触发文件读取、SVG `<style>` 预展开与 DOM 构建、`luaL_loadbuffer` 字节码编译、`glslang + SPIRV-Cross` PSO 编译。<br>**增量热重载保底**：基于 **`FsStamp -> reload_from_path() -> SHA-256`** 按单个资产内容哈希缓存不可变快照；修改某 1 个裸目录特效包的 `.lua`/`.frag` 代码时，其余未变组件的 PSO/DOM 与视频轨热解码会话 100% 原地复用。 |
| **L2 拓扑骨架层**<br>(`tracks[]`)<br>`~0.1–1 ms` | **严格仅限纯时空拓扑与算子连线**：<br>1. `tracks[].clips[]`：`id`、`type: "generator"`、`asset`、`timeline.{start, end}`、`layer`、`source.in`、`speed`、`reversed`、`overflow`；<br>2. 后置特效链 `clip.effects[]`（增删、改序、绑定 `asset`）；<br>3. 跨轨遮罩与多端口连线引用 `{ "from_effect": "<id>", "port": "mask" }`。 | 重跑 `compile_draft()` 更新 `Timeline` 与 `SequenceSpec` 并失效 `CachedRenderPlanBuilder`；**零文件 I/O、零 Lua/Shader 重编译**，100% 复用 L3 已编译资产缓存。 |
| **L1 热更参数层**<br>(`params`)<br>`< 0.05 ms`（60Hz 播放态零停播） | **100% 独占所有视觉样式、关键帧与业务输入**：<br>1. 片段空间与合成（`params.clips.<track>.<clip>`）：`transform`、`opacity`、`crop_*`、`blend_mode`、画布适配模式 `sizing_mode`（带 `view_box` 默认 `native_size`，无 `view_box` 默认 `fit_canvas`）；<br>2. 裸 SVG 声明式动效样式 `params.clips.<track>.<clip>.vector_style`：`trim_start`、`trim_end`、`trim_offset` 及全局 / `#node_id` 的 `fill`、`stroke`、`stroke_width`、`opacity` 关键帧；<br>3. 生成器业务参数 `params.clips.<track>.<clip>.args`（文案 `string`、配色 `color_rgba`、标量/向量关键帧，以及面向动态图表的不可插值只读结构化数据 `"json"` 映射为 Lua 只读代理表）；<br>4. 后置滤镜/转场参数 `params.effects.<effect_id>.{bypass, args}`。 | 仅原子发布 `runtime_->params` 与轻量 `generator_snapshot`，零管线重建：<br>- **L1 放大动态超采样**：L1 拉大 `transform.scale` 仅使下一帧 `GeneratorOp` 按新物理尺寸向 `IGpuContext::texture_pool()` 借纹理重绘，不升 L2/L3；<br>- **L1 包内动态 Pass 分支切换**：L1 调参（如 `glow: 0 -> 0.8`）使 Lua 返回从 1 个 `CanvasPass` 变为 4 个混合 Pass，封装在单算子求值内部完成，保持 100% 纯 L1。 |

---

## 9. 建议的分阶段实施路线（Milestones）

1. **Milestone 1：裁剪版 Skia 预编译底座与 `SkiaGpuBridge` 替换 ThorVG** *(✅ 已合入 `master`，连同 `P1-4 MaskApplyOp` 跨轨遮罩/调节层及 `P0-2` 内置明文 GLSL 编译器内核一并落地)*
   - 建立 `yacut-skia-prebuilt` 六端最小 `args.gn` 构建流水线；
   - 在 `hal::IRenderer` 落地 `hal::IVectorRenderer`（`MetalGpuContext` / `VulkanGpuContext` 零拷贝 `WrapBackendTexture` 直画 `RGBA16F` + CPU Raster 兜底 + SVG `<style>` 预展开器）；
   - 平滑替换现有 3 处 ThorVG 调用点（`svg_image_decoder.cpp`、`lottie_decoder.cpp`、`glyph_raster_cache.cpp` 完整 `COLRv1`），移除 `third_party/thorvg` 并完成全端单测与体积/性能基准对账。
2. **Milestone 2：`ClipKind::generator` + `GeneratorOp` 轨道生成源、声明式 SVG 动效与纯路径裸目录特效包接线**
   - 开放轨道 `"type": "generator"` 片段与 `GeneratorOp`（统一承接 `.yafx` / 裸目录 `EffectKind::generator`、外部 `.svg` 与 Lottie `.lot`/`.json`；带 `view_box` 默认 `native_size` + 紧凑 `content_rect` 支撑 `hit_test` / `--show-bounds` + 视口自适应 `raster_scale` 放大不糊 + 静态哈希 GPU 纹理缓存）；
   - 开放 L1 `vector_style`（`trim_start/end/offset` 描边生长与 `#id` 样式关键帧覆写）及生成器业务参数 `params.clips.<id>.args`（含只读 `"json"` 结构化入参）；
   - Draft v1 保持 100% 纯路径制，`draft_validator` 与编辑器原生支持 `.yafx` 归档包与开发期裸目录（含 `manifest.json` / `package.json`），并通过 `FsStamp -> reload_from_path() -> SHA-256` 自动热重载。
3. **Milestone 3：Lua 5.4 `svg.*` / `canvas.*`（含内置程序化特效画笔）/ `anim.*` / `text.*` 双模 DSL 与 `.yafx` `CanvasPass` 融合**
   - 在 `yacut::vector` 与 Lua 沙箱落地四大原生模块：`svg.render/escape/cache`（对齐 `fframes` `svgr!`）、`canvas.render/path/cache` + **一等公民内置程序化画笔 `canvas.shader`（`SkRuntimeEffect` SkSL 自动反射缓存）/ `canvas.noise`（`SkPerlinNoiseShader`）/ `canvas.*_gradient`**、`anim.timeline/interpolate/spring/stagger/noise2d`（对齐 `fframes` & `Remotion`）与 `text.measure/break_lines` + `SkTextBlob` 零误差绘制；
   - 在 `execute_yafx_package()` 打通 0 上游纹理输入的 `PassKind::vector_canvas` 与 `PassKind::custom_shader` 池化 `"rt_*"` `RGBA16F` 显存接力，并将完整 Lua DSL 与程序化画笔速查同步沉淀至 `yacut-editor` Skill。
4. **Milestone 4：正交多输出端口（`outputs[]` / `exports{}`）与 `MaskApplyOp` 联动（协同 `P1-5` / `P1-6`）**
   - 扩展 `.yafx` Manifest 与 `execute_yafx_package()` 支持多端口命名导出（含 `"input_a"` 原图零拷贝透传 + `"mask"` 旁路输出）；
   - 在 `PlanCompiler` 补齐 `effect_instance_id -> NodeId` 帧内记忆化表，打通抠像分路、程序化动态蒙版与跨轨 `MaskApplyOp` 的单次求值零拷贝共享闭环。
