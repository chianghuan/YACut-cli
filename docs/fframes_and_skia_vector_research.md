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
   - 草稿层不支持内联 SVG（`inline_svg`），也不支持通过 `AnimTrack` 关键帧驱动描边生长（`trim_path` / `stroke-dashoffset`）或按节点 `#id` 动态改色/变形；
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
| **`generator`** | **0 路输入** | **独立画面源（轨道 Clip / 贴纸对象）**：不消费上游视频帧，凭 `(progress, duration, resolution, args, 包内素材)` 生成画面 | **`VectorSourceOp`**（新增，与 `TextRenderOp` 同级） | Manifest 已定义，待接通 0 输入源算子路径 |
| **`filter`** | **1 路输入 (`input_a`)** | **片段修饰滤镜 / 调节层**：挂在 `clip.effects[]` 或调节层加工上游纹理 | **`EffectOp`** | ✅ 已通过 `execute_yafx_package()` 落地 |
| **`transition`** | **2 路输入 (`input_a`, `input_b`)** | **剪辑点交叠转场**：挂在 `track.transitions[]` 混合相邻镜头 | **`TransitionOp`** | ✅ 已通过 `execute_yafx_package()` 落地 |

**核心架构决策：Skia 在 `.yafx` 执行内核中是与 `ShaderPass` 平级的 `CanvasPass`，而在 `RenderPlan` 图层由新增的 0 输入源算子 `VectorSourceOp` 承接轨道贴纸/生成器（绝不硬塞进 1 输入的 `EffectOp`）**：

1. **为什么必须在 `.yafx` 内部将 Skia 做成 `Pass`（`PassKind::vector_canvas`）**：
   - 在 YACut 中，`execute_yafx_package()`（[`ops.hpp`](../src/yacut/editor/ops/ops.hpp)）并非某一个算子独占，而是所有 `.yafx` 特效包共享的多 Pass 执行内核。
   - 将 Skia 作为 `EffectEvalPlan::passes[]` 中的原生 Pass 类型（与 `PassKind::custom_shader` 共享池化 `"rt_*"` `RGBA16F` 纹理表），能让 **`generator`、`filter`、`transition` 三类包一次性全部获得 `Skia ↔ GLSL/MSL` 双向显存乒乓能力**（如 `filter` 包内先对 `input_a` 做毛玻璃 Shader 再进 Skia 画矢量圆角边框与文字；`transition` 包内先用 Skia 画动态 SVG 遮罩 `rt_mask` 再进 Shader 混合 `input_a`/`input_b`）。
2. **为什么在 `RenderPlan` 层必须独立 0 输入源算子 `VectorSourceOp`（而非复用 `EffectOp`）**：
   - `EffectOp` 是纯粹的 `1-in-1-out` 修饰节点（分辨率继承自 `inputs[0]`、异常时透传 `inputs[0]`、无片段几何身份）；
   - 轨道上的贴纸 / Generator Clip 是 **0 输入叶子源节点**（与 `TextRenderOp`、`ImageLoadOp`、`ClipDecodeOp` 同族），必须独立承担三大源节点职责：
     1. **视口自适应物理分辨率计算（`raster_scale`）**：根据自身 `view_box` × 本帧 Clip `transform.scale` 动态决定 GPU `SkSurface` 像素尺寸，保证贴纸放大 10 倍依然按高清矢量尺寸重绘、绝不模糊；
     2. **紧凑非空包围盒汇报（`content_rect`）**：对齐 `TextRenderOp`，将 `SkPicture` 紧凑外框写回 `OpContext`，支撑 `CompositorOp` `native_size` 中心锚点补偿、Review Deck 画布 `hit_test` 拾取与 `inspect-video --show-bounds`；
     3. **统一承接无 `.yafx` 的裸 `.svg` / `inline_svg` / `.lot` Lottie 贴纸**：无需为静态或简单描边 SVG 强套 `.yafx` 外壳，直接调用底层 `hal::IVectorRenderer`（配合内容哈希 GPU 纹理缓存）产出 `GpuTexture`，下游仍可自由串联 `0..N` 个标准 `EffectOp`（`clip.effects[]`）再汇入 `CompositorOp`。

```text
【第 1 层：RenderPlan 算子图（按拓扑输入路数与几何职责正交划分）】
  ┌─ 0 输入源节点 ──▶ VectorSourceOp (与 TextRenderOp / ImageLoadOp / ClipDecodeOp 同级)
  │                     ├─ 绑裸 .svg / inline_svg / .lot ──┐ (直调 HAL IVectorRenderer + 纹理缓存)
  │                     └─ 绑 EffectKind::generator ──────┼─▶ 调 execute_yafx_package(0 in)
  │                        (产出贴纸纹理后，下游可继续串 0..N 个 EffectOp → CompositorOp)
  ├─ 1 输入修饰节点 ─▶ EffectOp      (EffectKind::filter)     ─▶ 调 execute_yafx_package(1 in)
  └─ 2 输入转场节点 ─▶ TransitionOp  (EffectKind::transition) ─▶ 调 execute_yafx_package(2 in)

【第 2 层：.yafx 多 Pass 执行内核（execute_yafx_package + Lua 5.4 纯函数求值）】
  EffectEvalPlan.passes[] 支持两种原生 Pass 自由混排、共享池化 "rt_*" RGBA16F 纹理：
  ├─ PassKind::custom_shader  ──▶ 调 hal::ICustomShaderRenderer (GLSL / SPIR-V / MSL)
  └─ PassKind::vector_canvas  ──▶ 调 hal::IVectorRenderer       (录制的 sk_sp<SkPicture>)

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

## 6. AI Agent 编程模型：声明式 SVG + Lua 5.4 `sk.*` / `anim.*` 纯函数画布

遵循 **免外部编译器（Zero-Toolchain，六端含移动端即写即跑）** 与 **100% 每帧纯函数无状态（`f(sys, params) -> SkPicture / EffectEvalPlan`）** 两条红线，在内置 Lua 5.4.7 沙箱（[`lua_effect_evaluator.hpp`](../src/yacut/effect/lua_effect_evaluator.hpp)）中将 **SVG 静态造型优势** 与 **命令式 `SkCanvas` 动态编程优势** 合二为一：

### 6.1 面向大模型防踩坑的四大核心 API 设计

1. **无状态 Table 画笔 + 原生解析 SVG Path `d` 字符串**：
   - 摒弃易漏状态的 `setColor` / `setStrokeWidth` 过程式调用，画笔直接以 Lua Table 表达（`{ fill, stroke, stroke_width, cap, join, trim = {start, end}, dash, gradient, blur, shadow, blend }`），C++ 侧一次性映射为 `SkPaint`；
   - `sk.path("M 36 210 C 90 90, 180 65, 290 72")` 底层直调 `SkParsePath::FromSVGString`——让大模型直接在 Lua 中复用其最精通的 SVG Path 语法，免去手算多段贝塞尔控制点。
2. **完整 SVG 组件混排与局部覆写**：
   - `c:draw_svg(svg_asset_or_inline, rect, { trim_end = p, overrides = { ["#ring"] = { stroke = p.color } } })`，复杂静态徽章/图标直接用 SVG 表达，动态生长与改色由 Lua 接管。
3. **开放 Skia 三大几何与排版超能力**：
   - **路径度量与切线跟随（`SkPathMeasure`）**：`local x, y, deg = path:pos_tan(progress)`，一行代码实现箭头尖端、光点、指示器沿任意曲线切线平滑飞行；
   - **真实文字测量（桥接 YACut `FontRegistry` + HarfBuzz）**：`local m = sk.measure_text(text, font_style)`，先获取精确像素宽高再绘制自适应圆角底板（共享随包 `Inter` + `Noto Sans SC` 兜底字体与系统回落，彻底对齐字幕/花字渲染栈）；
   - **静态子树缓存（复刻 `fframes` 提速核心）**：`local grid = sk.cache("axis_v1", w, h, function(c) ... end)`，不变的坐标轴、网格底纹仅在首帧录制（可选栅格化驻留为 GPU `SkImage`），后续帧零重算复用。
4. **确定性动效数学库 `anim.*`**：
   - 内置无状态闭式物理弹簧 `anim.spring(t_sec, { stiffness, damping, mass })`、序列错峰 `anim.stagger(i, count, progress, overlap)`、常用缓动曲线 `anim.ease_*`，以及基于显式种子的确定性噪声 `anim.noise2d(x, y, seed)` / `anim.hash(i, seed)`（安全替代沙箱禁用的非确定性 `math.random`）。

### 6.2 Agent 编写样板示例（手绘生长曲线箭头 + 自适应弹簧胶囊标签）

```lua
function eval(sys, p)
  local t = sys.progress * sys.duration_sec
  local draw_p = anim.ease_out_cubic(math.min(t / 0.45, 1.0))
  local pop_scale = anim.spring(math.max(0.0, t - 0.35), { stiffness = 260, damping = 15 })

  return sk.canvas(function(c)
    -- 1. 用 SVG Path 定义弯折指引线，按 draw_p 描边生长
    local arrow_curve = sk.path("M 36 210 C 90 90, 180 65, 290 72")
    c:draw_path(arrow_curve, {
      stroke = p.accent_color, stroke_width = 6, cap = "round",
      trim = { 0.0, draw_p },
      shadow = { dx = 0, dy = 4, blur = 10, color = "#00000066" }
    })

    -- 2. 用 SkPathMeasure 取当前生长末端的精确坐标与切线角度，绘制箭头尖
    if draw_p > 0.02 then
      local tip_x, tip_y, tip_deg = arrow_curve:pos_tan(draw_p)
      c:with_transform({ x = tip_x, y = tip_y, rotate = tip_deg }, function()
        c:draw_path(sk.path("M -16 -9 L 2 0 L -16 9"), {
          stroke = p.accent_color, stroke_width = 6, cap = "round", join = "round"
        })
      end)
    end

    -- 3. 先测量文字真实宽度，再以弹簧曲线弹出自适应圆角标签卡
    if pop_scale > 0.001 then
      local tm = sk.measure_text(p.label, { size = 30, weight = 700 })
      local pad_x, pad_y = 20, 12
      local box_w, box_h = tm.width + pad_x * 2, tm.height + pad_y * 2
      c:with_transform({ x = 308, y = 72, scale = pop_scale, anchor = { 0, 0.5 } }, function()
        c:draw_rrect({ 0, -box_h * 0.5, box_w, box_h }, 14, {
          fill = "#14161CE6", stroke = p.accent_color, stroke_width = 2
        })
        c:draw_text(p.label, pad_x, tm.baseline_centered, {
          size = 30, weight = 700, color = "#FFFFFFFF"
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
下层视频 input_a ─▶ [Pass 1: GLSL 降采样毛玻璃模糊] ──(rt_glass)──┐
                                                                ▼
参数 / 内嵌 SVG ──▶ [Pass 2: Skia GPU 矢量画布 (裁剪毛玻璃 + 画矢量边框/图表/文字)]
                                                                │ (rt_card, RGBA16F)
                                                                ▼
                   [Pass 3~4: GLSL HDR 霓虹辉光 / 3D 透视微倾 / 边缘色散] ──▶ final
```

1. **线性 HDR 电影级矢量贴纸（`Skia rt_vec ──▶ .yafx Optical Shaders`）**：
   - 彻底消除传统 SVG / Lottie 的扁平“PPT 塑料感”：Skia 直接在 `RGBA16F` 表面用 `SkColor4f` 绘制 `> 1.0` 超白 HDR 高光描边，后接 `.yafx` 多级半分辨率物理辉光（Bloom）、火焰噪波扰动、色散或 3D 透视变换，在 HDR 显示器与 10-bit 导出中直出真实霓虹灯管质感。
2. **真·下层视频毛玻璃动态信息卡（`input_a ──▶ .yafx Blur ──▶ Skia Clip & UI`）**：
   - Pass 1~2 将下层视频 `input_a` 降采样双 Pass 高斯模糊并提亮为 `rt_glass`；Pass 3 进入 Skia 画布，以弹簧展开的圆角矩形 `clip_rrect` 裁入 `rt_glass`，再叠画 1px 渐变高光内描边、SVG 图标与自适应文字，全程 0 CPU 回读。
3. **任意矢量设计驱动的高级转场与遮罩（`Skia rt_mask ──▶ .yafx Transition`）**：
   - 免去在 GLSL 中手推复杂几何 SDF：转场 Pass 1 用 Skia 绘制品牌 SVG Logo 放大穿透、几十块错峰旋转百叶窗或手绘笔刷擦除动画至 `rt_mask`，Pass 2 用十余行 Shader 以 `rt_mask` 混合 `input_a` 与 `input_b` 并附加边缘燃烧亮带。
4. **反向纹理注入与 SkSL 画笔着色器（`rt_fluid / input_a ──▶ SkPaint Shader`）**：
   - 前置 Shader Pass 产出的动态流体/噪波纹理 `rt_fluid` 或视频纹理可直接作为 Skia `SkPaint` 的图像填充源，或结合 Skia 内置 `SkRuntimeEffect`（SkSL）沿任意矢量路径抗锯齿边缘着色。

---

## 8. 草稿交付形态与 L3 / L2 / L1 严格物理归属规范

### 8.1 三档渐进交付与“内联创作 → `.yafx` 固化”双态闭环

与 [next_priorities.md](./next_priorities.md) `P0-2 inline_effect` 完全对齐，按场景复杂度提供三档无缝体验：

1. **档位 1（零脚本声明式贴纸）**：L3 `assets` 声明 `"kind": "vector"`（引用外部 `.svg` / `.lot` 文件，或直接写内联 `"svg": "<svg ...>"` 字符串免落盘零碎文件）；轨道挂 `"type": "vector"` Clip（默认 `LayerSizingMode::native_size` 居中贴纸语义），L1 `vector_style` 直接用关键帧驱动 `trim_start/end` 描边生长与 `#id` 改色。
2. **档位 2（AI 现场代码创作，单份 `draft.json` 自包含）**：L3 `assets` 声明内联生成器（`"kind": "inline_effect"`, `"effect_kind": "generator"`, 携带 `view_box`、`params`、`lua` 及可选 `shaders` / `svgs`）；轨道作为 Clip 挂载，全部业务参数放 L1 供 Review Deck 毫秒热调，配合 `yacut validate` 与 `inspect-video --onion` 自检。
3. **档位 3（一键固化沉淀组件库）**：验收满意后通过 `yacut effect pack` 一键打包为标准单文件 `.yafx` 组件包，跨草稿直接按 `asset` 引用并传入不同 L1 参数复用。

### 8.2 L3 / L2 / L1 严格物理归属表（100% 单一事实源，零双入口退化）

吸取早期 `ClipKind::text` 在 L2 `clips[]` 与 L1 `params` 双处可写文案易误触发 L2 重建的经验，新引入的矢量贴纸与生成器严格实行 **物理单一归属**——凡视觉样式与业务数据 **100% 独占归入 L1 `params`**，确保 `diff_draft_level()` 与 `YACutEditor::update_params()` 永远命中最小代价快车道：

| 层级与触发代价 | 归属字段范围 | 运行期引擎动作与不变量 |
| :--- | :--- | :--- |
| **L3 重资源层**<br>(`canvas` + `assets{}`)<br>`~10–100 ms` | 1. 外部路径 `assets.<id>.path`（`.svg` / `.lot` / `.yafx`）；<br>2. 内联源码：`"svg"` XML、`"lua"` 脚本、`"shaders"` GLSL；<br>3. 组件契约：`params[]` 参数 Schema、`outputs[]` 多输出端口列表、固有设计画框 `view_box: [w, h]`、发光外扩 `bounds_padding`。 | 触发文件读取、SVG `<style>` 预展开与 DOM 构建、`luaL_loadbuffer` 字节码编译、`glslang + SPIRV-Cross` PSO 编译。<br>**增量保底**：按**单个 Asset 内容 SHA-256** 缓存不可变快照；修改某 1 个内联贴纸代码时，其余未变贴纸的 PSO/DOM 与视频轨热解码会话 100% 原地复用。 |
| **L2 拓扑骨架层**<br>(`tracks[]`)<br>`~0.1–1 ms` | **严格仅限纯时空拓扑与算子连线**：<br>1. `tracks[].clips[]`：`id`、`type: "vector"`、`asset`、`timeline.{start, end}`、`layer`、`source.in`、`speed`、`reversed`、`overflow`；<br>2. 后置特效链 `clip.effects[]`（增删、改序、绑定 `asset`）；<br>3. 跨轨遮罩与多端口连线引用 `{ "from_effect": "<id>", "port": "mask" }`。 | 重跑 `compile_draft()` 更新 `Timeline` 与 `SequenceSpec` 并失效 `CachedRenderPlanBuilder`；**零文件 I/O、零 Lua/Shader 重编译**，100% 复用 L3 已编译资产缓存。 |
| **L1 热更参数层**<br>(`params`)<br>`< 0.05 ms`（60Hz 播放态零停播） | **100% 独占所有视觉样式、关键帧与业务输入**：<br>1. 片段空间与合成（`params.clips.<track>.<clip>`）：`transform`、`opacity`、`crop_*`、`blend_mode`、画布适配模式 `sizing_mode`（默认 `native_size`，可选 `fit_canvas`）；<br>2. 裸 SVG 声明式动效样式 `params.clips.<track>.<clip>.vector_style`：`trim_start`、`trim_end`、`trim_offset` 及全局 / `#node_id` 的 `fill`、`stroke`、`stroke_width`、`opacity` 关键帧；<br>3. 生成器贴纸业务参数 `params.clips.<track>.<clip>.args`（文案 `string`、配色 `color_rgba`、标量/向量关键帧，以及面向动态图表的不可插值只读结构化数据 `"json"` 映射为 Lua 只读代理表）；<br>4. 后置滤镜/转场参数 `params.effects.<effect_id>.{bypass, args}`。 | 仅原子发布 `runtime_->params` 与轻量 `vector_snapshot`，零管线重建：<br>- **L1 放大动态超采样**：L1 拉大 `transform.scale` 仅使下一帧 `VectorSourceOp` 按新物理尺寸向 `IGpuContext::texture_pool()` 借纹理重绘，不升 L2/L3；<br>- **L1 包内动态 Pass 分支切换**：L1 调参（如 `glow: 0 -> 0.8`）使 Lua 返回从 1 个 `CanvasPass` 变为 4 个混合 Pass，封装在单算子求值内部完成，保持 100% 纯 L1。 |

---

## 9. 建议的分阶段实施路线（Milestones）

1. **Milestone 1：裁剪版 Skia 预编译底座与 `SkiaGpuBridge` 替换 ThorVG**
   - 建立 `yacut-skia-prebuilt` 六端最小 `args.gn` 构建流水线；
   - 在 `hal::IRenderer` 落地 `hal::IVectorRenderer`（`MetalGpuContext` / `VulkanGpuContext` 零拷贝 `WrapBackendTexture` 直画 `RGBA16F` + CPU Raster 兜底 + SVG `<style>` 预展开器）；
   - 平滑替换现有 3 处 ThorVG 调用点（`svg_image_decoder.cpp`、`lottie_decoder.cpp`、`glyph_raster_cache.cpp` 完整 `COLRv1`），移除 `third_party/thorvg` 并完成全端单测与体积/性能基准对账。
2. **Milestone 2：`ClipKind::vector` + `VectorSourceOp` 高清贴纸与声明式 SVG 动效**
   - 开放草稿内联/外部 SVG 与 Lottie 的 `"type": "vector"` 轨道贴纸片段（默认 `native_size`、紧凑 `content_rect` 支撑 `hit_test` / `--show-bounds`、视口自适应 `raster_scale` 放大不糊 + 静态哈希 GPU 纹理缓存）；
   - 开放 L1 `vector_style`（`trim_start/end/offset` 描边生长与 `#id` 样式关键帧覆写）。
3. **Milestone 3：Lua 5.4 `sk.*` / `anim.*` 画布与 `.yafx` `CanvasPass` 融合（协同 `P0-2 inline_effect`）**
   - 在 Lua 沙箱落地 `SkPictureRecorder` 绑定（`sk.path`、`SkPathMeasure`、`sk.measure_text` 桥接 HarfBuzz、`sk.cache` 静态子树缓存、`anim.spring` / `stagger` / `noise2d`）及只读结构化 `"json"` L1 参数；
   - 在 `execute_yafx_package()` 打通 `PassKind::vector_canvas` 与 `PassKind::custom_shader` 双向 `"rt_*"` 显存乒乓，并与 `P0-2` 合流支持草稿内联 `generator` 与 `yacut effect pack` 固化。
4. **Milestone 4：正交多输出端口（`outputs[]` / `exports{}`）与 `MaskApplyOp` 联动（协同 `P1-4` / `P1-5` / `P1-6`）**
   - 扩展 `.yafx` Manifest 与 `execute_yafx_package()` 支持多端口命名导出（含 `"input_a"` 原图零拷贝透传 + `"mask"` 旁路输出）；
   - 在 `PlanCompiler` 补齐 `effect_instance_id -> NodeId` 帧内记忆化表，打通抠像分路、矢量动态蒙版与跨轨 `MaskApplyOp` 的单次求值零拷贝共享闭环。
