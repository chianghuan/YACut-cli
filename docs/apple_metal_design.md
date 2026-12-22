# Apple Metal GPU 颜色链路与合成器架构设计及执行计划

本文档记录 YACut.CLI 引入 Apple Metal GPU 渲染后端（颜色转换 + 朝向归一化 + 多轨合成 + `CAMetalLayer` 上屏 + `VideoToolbox` 原生缓冲导入）的分层隔离方案、GPU 上下文与执行器管理决策，以及分阶段执行计划。

> **状态**：Milestone 1–3 已在 macOS 与 iOS 15+ 全面落地：`VideoToolbox` 8-bit `NV12` 与 10-bit `P010`（`x420`/`xf20`）零拷贝 Metal 导入、`Metal → IOSurface CVPixelBuffer → VideoToolbox` 零回读导出、`RGBA16F` 线性工作空间、EDR HDR 监视器直通上屏（macOS / iOS 16+）、Post-ODT 字幕叠层、3D LUT / OCIO IDT+ODT，以及轻/深挂起缓存裁剪与前后台 GPU 提交保护均已实现并验证。本文保留设计背景并同步当前实现状态。

---

## 1. 架构原则与管线拓扑

### 1.1 核心决策：单轨 GPU 处理与 Compositor 严格分离

虽然可以将单轨 YUV→RGB 融合进 Compositor 减少一次 Draw Call，但综合平台 Draw Call 余量与中长期架构演进，明确采用**单轨处理与 Compositor 分离**的设计：

```text
[片段 A] ClipDecodeOp (ClipDecoder → 8/10-bit YUV/YUVA/RGB 或 VideoToolbox CVPixelBuffer)
           → ColorNormalizeOp (零拷贝导入或上传 Metal 纹理 + 单轨 GPU Pass：硬件双线性色度采样 + Range/Matrix + PQ/HLG EOTF / BT.2390 / 3D LUT IDT + 朝向/SAR 归一化 → 工作空间 RGBA16F / BGRA8 纹理)
           → [可选：EffectOp（已实现，执行 `.yafx` 特效包）/ MaskApplyOp（IR 预留，当前透传）]
           ┐
           ├──► TransitionOp / CompositorOp（多路工作空间纹理 Transform + Opacity + 6 种 Blend（source_over / add / multiply / screen / overlay / soft_light）/ 交叠转场）
           ┘
[片段 B] ...（同上，由 execute_render_plan 并行求值）
           │
           ▼
     PreviewSink → MetalLayerPresenter / CAMetalLayer（支持 SDR sRGB 与 EDR HDR `RGBA16Float` 线性直通 + ODT 3D LUT，GPU 直接上屏，避免 CPU 回读）
     ExportSink  → 优先 `Metal → IOSurface CVPixelBuffer → VideoToolbox` 零回读直通，或按请求经 GPU Compute 回读 `NV12` / `P010` / `BGRA8` 进编码器
```

**这样拆分的收益**：
1. **职责正交**：
   - `ColorNormalizeOp`（底层调 `hal::IColorConvertRenderer::render()`）专职把任意源像素格式与色彩空间归一化到统一工作空间纹理；
   - `CompositorOp`（底层调 `hal::ICompositorRenderer::render()`）只处理统一工作空间纹理的多路叠加与混合（全部 6 种混合模式：`source_over / add / multiply / screen / overlay / soft_light`）；
   - `TransitionOp` / `EffectOp` / `MaskApplyOp` 作为独立 `RenderPlan` 算子节点位于 `ColorNormalizeOp` 与 `CompositorOp` 之间；其中 `EffectOp`（`src/yacut/editor/ops/effect_op.cpp`）已实现真实 `.yafx` 特效包执行，仅 `MaskApplyOp` 当前为透传。
2. **流水线最大化交叠**：先解码完的轨道立即提交单轨 GPU 色彩与特效 Pass，无需等待其他慢轨道，最大化多轨流水线并行度。

---

## 2. 分层与分平台隔离方案（核心层零 `#ifdef`）

| 层次 | 路径 | 职责与隔离约束 |
|---|---|---|
| **HAL 抽象层** | `src/yacut/hal/renderer.hpp` | 纯跨平台、零平台 SDK 头文件：<br>1. `PixelFormat` 补齐 `yuv420p`（与现有 `nv12 / bgra8 / rgba8` 对齐）；<br>2. 渲染能力按接口族拆分：`hal::ICompositorRenderer`（多轨合成，必需）、`hal::IColorConvertRenderer`（单轨色转与可选朝向/SAR 归一化，可选）与 `hal::ICustomShaderRenderer`（`.yafx` 自定义片段着色器、包内静态纹理上传与内置 1×1 占位纹理，可选），三者渲染动作统一为 `render()`；<br>3. `hal::IRenderer` 退化为能力入口：`context()` / `compositor_renderer()` / `color_convert_renderer()` / `custom_shader_renderer()`，本身不承载具体渲染语义。 |
| **渲染求值层** | `src/yacut/editor/render_node_evaluator.{hpp,cpp}` 与 `src/yacut/editor/ops/` | 纯跨平台算子求值（各算子实现按职责拆分在 `src/yacut/editor/ops/` 下）：`ColorNormalizeOp` 运行在 `IGpuContext::executor()` 上，调用 `hal::IColorConvertRenderer::render()` 异步产出工作空间 `native_texture`；同时服务 Apple Metal 与 Vulkan 后端。 |
| **Apple 共享层** | `src/yacut/platform/apple/` | **macOS 与 iOS 共用**（与 `VideoToolbox` / `ImageIO` 同级）：<br>- `metal_texture_storage.hpp`：共享 `MetalTextureStorage : hal::GpuTexture` ODR 定义，统一承接池化、静态与内置占位纹理；<br>- `metal_gpu_context.{hpp,mm}`：实现 `hal::IGpuContext`（`MTLDevice`、`MTLCommandQueue`、`CVMetalTextureCacheRef`、纹理池、`MTLSharedEvent`、8/10-bit `CVPixelBuffer` 导入、`IOSurface` 零回读导出与非阻塞 `trim_caches()` 缓存裁剪）；<br>- `metal_renderer.{hpp,mm}`：实现 `hal::IRenderer`（能力入口）与 `hal::ICompositorRenderer` / `hal::IColorConvertRenderer` / `hal::ICustomShaderRenderer`（合成、色转与 `.yafx` 自定义着色器分别落在 `metal_compositor_renderer.mm` / `metal_color_convert_renderer.mm` / `metal_custom_shader_renderer.mm`，支持 `.metallib` 优先 + `metal_msl` 回退，真机/macOS 通过 `#if !TARGET_OS_SIMULATOR` 守卫启用 `MTLBinaryArchive` 磁盘缓存）；<br>- `metal_layer_presenter.{hpp,mm}`：共享 `MetalLayerPresenter`，负责 `CAMetalLayer` 零回读上屏、EDR HDR 线性直通（`RGBA16Float` + `extendedLinearDisplayP3` / `extendedLinearITUR_2020`）、ODT 3D LUT、`refresh_display_colorspace()` 与 `nextDrawable == nil` / 零尺寸静默跳帧；<br>- 在 `apple_backends.cpp` 注册 `BackendKind::renderer`（`"apple_metal"`）。 |
| **macOS 窗口层** | `src/yacut/platform/macos/` | 仅负责 AppKit 窗口胶水：`cocoa_metal_presenter.mm` 作为薄 AppKit EDR 适配层对接共享 `MetalLayerPresenter` 完成 `CAMetalLayer` 上屏；`cocoa_window.mm` 监听 `NSApplicationDidChangeScreenParametersNotification` 及窗口跨屏/配置变化回调刷新 EDR headroom 与显示色彩空间；保留 `cpu_buffer` → `CGImage` 兼容兜底路径。 |
| **iOS 窗口层** | `src/yacut/platform/ios/` | 复用全部 `platform/apple/` 代码（含 `MetalGpuContext` 与 `MetalLayerPresenter`）：`ios_video_surface.{hpp,mm}`（`IosVideoSurface`）封装宿主 `UIView` 持有的 `CAMetalLayer`，支持 `replace_layer()` / `detach_layer()` 同步 `[CATransaction]` 层热替换与前后台 GPU 提交门控（杜绝后台 Metal 提交触发 `SIGKILL`）。 |
| **Editor 管线层** | `src/yacut/editor/video_pipeline.cpp` | 运行时通过 `renderer_.color_convert_renderer()` 能力查询自动决定 `ColorNormalizeOp` 路径：<br>- **GPU 路径**：直接上传/导入原生纹理并走 `IColorConvertRenderer::render()` → `ICompositorRenderer::render()`；<br>- **CPU 兜底路径**（无 GPU 环境 / Mock / 特殊格式）：自动回落 CPU SIMD 色彩转换与几何变换。 |

---

## 3. GPU 上下文与执行器分配管理方案

### 3.1 执行器划分（3 类角色清晰隔离）

| 角色 | 执行器 | 承载节点 / 操作 | 设计考量 |
|---|---|---|---|
| **GPU 编码与提交执行器** | `MetalGpuContext` 内持有的专属单线程 `SerialExecutor`（独立 1 线程，与 `EditorRuntime::pool` 物理隔离） | `ColorNormalizeOp`、`EffectOp`、`TransitionOp`、`CompositorOp` 的纹理池借还、外部纹理导入、`MTLCommandBuffer` 编码与 `commit` | 1. 满足 `IGpuContext` 单线程亲和契约（零锁，兼容 Vulkan/OpenGL）；<br>2. **避免被 CPU 重算力饿死**（类似 `audio_pool` 物理隔离）：CPU 软解/倒放塞满通用 `pool` 时，轻量 GPU 编码（~0.1–0.2ms/帧）仍可即时提交；<br>3. 渲染算子与 GPU 编码不拆分两个 CPU 线程，避免无意义的线程切换，同时 `execute_render_plan` 通过 `when_all` 并行拉取各解码片段。 |
| **GPU 硬件异步执行** | `id<MTLCommandQueue>` + `addCompletedHandler` | Shader 计算、色转、合成渲染 | **严禁 `waitUntilCompleted` 阻塞 CPU 线程**：`commit` 后注册 `addCompletedHandler` 唤醒 `CallbackAwaiter` 并立即让出 `gpu` 线程，实现 CPU 编码下一帧/下一轨与 GPU 硬件执行的完全流水线重叠。 |
| **节律上屏执行器** | 现有 `EditorRuntime::present` (`SerialExecutor` + `present_timer`) | `PreviewSink` 按主时钟节律触发 `CAMetalLayer` 绘制上屏 | 节律等待不阻塞 GPU 编码线程；`CAMetalLayer` 支持非主线程 `nextDrawable` / `presentDrawable`，不阻塞 AppKit 主线程。 |

### 3.2 GPU 上下文归属、显存池与安全拆除

- **设备共享、队列隔离**：单进程共享同一个 `MTLCreateSystemDefaultDevice()`，但每个 `MetalRenderer` 实例（例如预览会话 vs 离线导出会话）各自持有独立的 `MTLCommandQueue` 与 `FrameBufferPool`，并发执行互不争抢、拆除互不干扰。
- **统一内存（UMA）优化**：Apple Silicon 上 CPU 上传软解 YUV 纹理以及导出回读输出纹理均使用 `MTLStorageModeShared`，免除额外 staging buffer 拷贝。
- **纹理池键与复用**：严格按 `(TextureKind, PixelFormat, width, height)` 分池（D17，禁止混池），由 `FrameBufferPool` + `BufferTraits::reset` 复用 `MTLTexture` 并清理上游 `FrameRef owner`。
- **安全拆除顺序**：`stop/pause → 排空所有在途协程（等待已 commit 的 MTLCommandBuffer 回调全部收束） → on_pipeline_destroy() 释放纹理池 → 拆管线 → 销毁 MetalGpuContext`，避免 `MTLTexture` / `FrameRef` 悬空与 UAF。
- **非阻塞缓存裁剪（`MetalGpuContext::trim_caches()` / `MetalRenderer::trim_caches()`）**：
  - 面向移动端轻挂起（`SuspendLevel::light`）与内存告警（`didReceiveMemoryWarning`），以非阻塞方式仅销毁各池空闲链表中的保留纹理（对 `pools`、`upload_pools`、`export_cv_pools` 与 `imported_cv_pool` 调用 `clear_retained()`），**绝不销毁 `FrameBufferPool` 实例本身**，在途帧（`live_count > 0`）仍由引用计数保活，天然线程安全；
  - 同步调用 `CVMetalTextureCacheFlush(cv_cache, 0)` 回收 `CVMetalTextureCache` 中已归零的 `IOSurface` 纹理包装（配合建池时 10ms `kCVMetalTextureCacheMaximumTextureAgeKey` 防止高频 Scrub 显存滞留），并释放瞬态回读共享缓冲（`rb_primary_buf` / `rb_uv_buf`）、字幕上传纹理与 LUT 缓存（`MetalRenderer::trim_caches()` 额外清空 `lut3d_cache`）。
- **iOS Simulator `MTLBinaryArchive` 序列化守卫**：`metal_custom_shader_renderer.mm` 中 MSL 源码回退路径的 `MTLBinaryArchive` 磁盘缓存（`build_pso_with_binary_archive()`）使用 `#if !TARGET_OS_SIMULATOR` 隔离——因 iOS Simulator 的 Metal 运行时不支持 `[archive serializeToURL:error:]`（内部会触发 `MTLReportFailure` 中止进程），模拟器环境直接编译 PSO，macOS 与 iOS 真机正常享受二进制归档缓存加速。

---

## 4. Metal 着色器与色彩管理规格

### 4.1 单轨 `GpuColorConvert` Pass
- **输入格式**：覆盖 16 种核心 8/10-bit `core::PixelFormat`（9 种 8-bit：`nv12`、`yuv420p/422p/444p`、`yuva420p/422p/444p`、`bgra8`、`rgba8`；7 种 10-bit：`p010`、`yuv420p10le/422p10le/444p10le`、`yuva420p10le/422p10le/444p10le`，通过 `R16Unorm`/`RG16Unorm` 与 `sample_scale` 复用 2/3/4-plane Shader）。
- **色度上采样**：纹理 Sampler 开启 `MTLSamplerMinMagFilterLinear` + `ClampToEdge`，利用 GPU 硬件免费完成 4:2:0/4:2:2 双线性色度上采样，并预留 `chroma_location` 亚像素偏移 uniform。
- **色彩管理（8/10-bit SDR & HDR + ACES 2.0 / OCIO 完整覆盖）**：
  - `ColorRange`：`limited`（MPEG/TV）与 `full`（PC/JPEG）；
  - `MatrixCoefficients`：`BT.601`、`BT.709`、`BT.2020 NCL`；
  - `TransferFunction` & HDR 色调映射：sRGB / BT.709 / Linear / **PQ (ST 2084)** / **HLG (ARIB STD-B67 + BT.2100 OOTF)** EOTF，配合 **ITU-R BT.2390 EETF** HDR→SDR 色调映射（`bt2020_hdr` / `aces_cg` 模式下保留线性 HDR 高光）；
  - `ColorPrimaries` & 3D LUT：线性光 3×3 色域矩阵（含 Bradford CAT）与 **ACES 2.0 / OpenColorIO v2 / `.cube` 3D LUT（`texture3d` IDT/ODT）**。
- **展示几何归一化**：通过顶点 UV 变换在同一次 Pass 内顺手完成 `SAR 缩放 → 水平翻转 → 顺时针旋转（0/90/180/270）`，无需独立 CPU 几何变换。
- **输出**：桌面 Metal 默认输出 `RGBA16F` 线性工作空间 `native_texture`（池化复用），亦支持按请求输出 `BGRA8Unorm`。

### 4.2 多轨 `Compositor` Pass
- **输入**：若干层工作空间 `RGBA16F` / `BGRA8` / `RGBA8` `native_texture`（有序列表）。
- **每层能力**：列主序 4×4 `transform`、`opacity`、全部 6 种混合模式（`source_over` / `add` / `multiply` / `screen` / `overlay` / `soft_light`）。
- **输出**：由单次请求 `RenderRequest::output`（及导出侧 `ReadbackTarget`）显式指定（已彻底移除旧的全局 `RendererConfig::output.kind`）；桌面 Metal 默认渲染至 `RGBA16F` 线性工作空间（预览直出 `CAMetalLayer`），导出侧支持 `Metal → IOSurface CVPixelBuffer → VideoToolbox` 零回读直通，以及 GPU `NV12` / `P010` / `BGRA8` 回读给编码器/抓帧/单测。

### 4.3 macOS / iOS 显示端色彩空间与呈现健壮性
- **统一 `MetalLayerPresenter` 上屏与静默跳帧保护**：由共享 `MetalLayerPresenter`（`src/yacut/platform/apple/metal_layer_presenter.{hpp,mm}`）驱动 `CAMetalLayer`：SDR 模式走 `kCGColorSpaceSRGB`，HDR/EDR 模式协商 `MTLPixelFormatRGBA16Float` + `extendedLinearDisplayP3` / `extendedLinearITUR_2020` / `extendedLinearSRGB` 线性直通，并支持 ODT 3D LUT 与 Post-ODT 字幕叠层。当 `present_texture()` 检测到 `layer.drawableSize` 宽或高 `<= 0` 或 `[layer nextDrawable]` 返回 `nil`（退后台瞬间、最小化或高负载抢占）时，直接返回成功静默跳过本帧，不作为 `ErrorCode::render_failed` 终止播放。
- **macOS 显示参数热刷新**：`cocoa_metal_presenter.mm` 作为薄 AppKit EDR 胶水；`cocoa_window.mm` 中的 `YACutWindowDelegate` 与 `YACutAppDelegate` 监听 `NSApplicationDidChangeScreenParametersNotification`（并响应 `windowDidChangeScreen:`、`windowDidChangeScreenProfile:`、`windowDidChangeBackingProperties:`），在主线程触发 `refresh_screen_parameters_main_thread()` 同步更新 `CAMetalLayer` 的 `contentsScale` / `drawableSize`，并调用 `MetalLayerPresenter::set_display_edr_headroom()` 与 `refresh_display_colorspace()` 动态刷新 EDR 净空与显示色彩空间。
- **iOS `IosVideoSurface` 热替换与零后台 GPU 提交**：`src/yacut/platform/ios/ios_video_surface.{hpp,mm}` 封装宿主 `CAMetalLayer` 并共享 `MetalGpuContext` / `MetalLayerPresenter`：
  - `replace_layer()` / `detach_layer()` 在 `submit_mutex` 保护下先 `detach()` 旧 `MetalLayerPresenter`，在发布新 presenter 之前于同步 `[CATransaction begin]` / `[CATransaction setDisableActions:YES]` / `[CATransaction commit]` 事务内完成 `pixelFormat`、`framebufferOnly`、`drawableSize`、`colorspace` 初始化，杜绝异步主队列回调晚于首帧 HDR EDR `present()` 或 `resize()` 覆盖层状态；
  - 通过 `set_backgrounded(true)` 与 `UIApplicationDidEnterBackgroundNotification` 监听，先置位原子标志 `backgrounded`，再获取 `submit_mutex` 串行排空正在进行的 `present_with_subtitle()` 并释放临时上传纹理 `cpu_upload_tex`，确保退后台后**零 Metal GPU 提交**（防止触发 iOS 后台 GPU `SIGKILL`）；刻意仅在 `DidEnterBackground` 阻断，不在 `WillResignActive` 阻断以免系统弹窗/相册选择器导致丢首帧。

---

## 5. 分阶段执行计划

### Milestone 1：HAL 扩展 + GPU 色转算子 + Apple Metal 核心后端 + 单测
- **交付物**：
  1. `hal/renderer.hpp`：新增 `PixelFormat::yuv420p`、`ColorConvertRequest`、`hal::IColorConvertRenderer` 与 `IRenderer::color_convert_renderer()` 默认接口；
  2. `RenderNodeEvaluator`：`ColorNormalizeOp` GPU 色彩转换与方向归一化实现；
  3. `platform/apple/metal_gpu_context.{hpp,mm}` + `metal_renderer.{hpp,mm}`（含 MSL 着色器与 PSO 缓存，实现 `IGpuContext`、`ICompositorRenderer`、`IColorConvertRenderer`、`IRenderer`，并注册到 `apple_backends.cpp`）；
  4. `tests/unit/metal_renderer_test.cpp`（Apple 专属）：验证 `nv12 / yuv420p / bgra8`、full/limited range、BT.601/709/2020、Display P3→BT.709、旋转/翻转、`source_over/add/multiply`、多轨叠加，与 CPU 参考实现逐像素误差 ≤ 2 LSB；验证快速 Cancel / 连续析构零泄漏。
- **验收标准**：全量单测在 Release + `-Werror` 下 100% 通过。

### Milestone 2：接入 `VideoPipeline` + macOS `CAMetalLayer` GPU 直接上屏
- **交付物**：
  1. `editor/video_pipeline.cpp` & `render_node_evaluator.cpp`：按 `renderer_.color_convert_renderer()` 自动走 GPU `ColorNormalizeOp → CompositorOp` 直出路径；
  2. `platform/apple/metal_layer_presenter.{hpp,mm}` & `platform/macos/{cocoa_window.mm, cocoa_metal_presenter.mm, cocoa_surface.{hpp,cpp}}`：由共享 `MetalLayerPresenter` 驱动 `CAMetalLayer`（零回读上屏、EDR HDR `RGBA16Float` + `extendedLinearDisplayP3`/`extendedLinearITUR_2020` 与 ODT 3D LUT），`cocoa_metal_presenter.mm` 仅作薄 AppKit EDR 胶水，保留 CPU 渲染器兼容切换；
  3. 实测 `yacut_macos_preview` 播放草稿 01（1080p60）与多轨/旋转草稿、大幅度连续 Scrub 的帧耗时与色彩一致性。
- **验收标准**：`macos_preview` 走 GPU 直出时播放与 Scrub 流畅，色彩与 QuickTime 一致，退出排空无泄漏。

### Milestone 3：`VideoToolbox` 原生缓冲零拷贝导入/导出与 HDR / 色彩管理闭环（已完成）
- **交付物（均已实现并在 macOS arm64 实机验证）**：
  1. `VideoToolboxVideoDecoder` 支持直接输出持有 `CVPixelBufferRef` 的 8-bit `NV12` 与 10-bit `P010`（`x420`/`xf20`）`TextureKind::platform_buffer` 帧（保留 CPU 输出供软链路/单测）；
  2. `MetalGpuContext::import_texture()` 通过 `CVMetalTextureCacheCreateTextureFromImage` 零拷贝映射 8/10-bit Y/UV `MTLTexture`，并支持 `Metal → IOSurface CVPixelBuffer → VideoToolbox` 零回读导出；
  3. 桌面 Metal 默认 `RGBA16F` 线性工作空间、EDR HDR 监视器直通上屏（`MetalLayerPresenter` + `cocoa_metal_presenter.mm`）与 3D LUT / OCIO IDT+ODT 全链路打通。
- **验收标准**：1080p / 4K 8/10-bit 播放、Scrub 与导出均实现零整帧 CPU 拷贝；macOS arm64 实机全量单测与压测稳定通过。
