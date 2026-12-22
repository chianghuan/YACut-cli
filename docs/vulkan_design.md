# 跨平台 Vulkan GPU 渲染后端与 Windows 色彩管理设计

本文档记录 YACut.CLI 引入**跨平台共享 Vulkan GPU 后端**（服务 Windows / Linux / Android / 鸿蒙，严格与 Apple Metal 隔离）以及 **Windows 显示端 / 静态图色彩修正** 的分层架构与执行计划。

> **状态**：Vulkan 颜色转换（16 种 8/10-bit 核心格式 + 3D LUT / OCIO）、多轨合成（6 种混合模式）、GPU 计算回读（`BGRA8`/`RGBA8`/`NV12`/`P010`）、Windows Win32 上屏（含 HDR10/scRGB SwapChain）、**Android 8.0+ 原生上屏壳**（`VK_KHR_android_surface` + `AndroidVideoSurface` 零回读上屏 + Post-ODT 字幕叠层 + 无 Vulkan 自动 `ANativeWindow_lock` CPU 回退）以及外部显存零拷贝导入（Windows `D3D11VA ↔ Vulkan` `VK_KHR_external_memory_win32` 与 Linux `VA-API DMA-BUF ↔ Vulkan` `VK_EXT_external_memory_dma_buf`）均已落地；Linux 桌面窗口壳、OHOS 窗口壳与 Android `AHardwareBuffer` 外部显存零拷贝导入仍为规划。

---

## 1. 跨平台隔离原则（核心零 `#ifdef`，Apple 保持 Metal）

沿用与 [apple_metal_design.md](apple_metal_design.md) 完全对称的抽象边界，保证核心引擎与 Apple 端零侵入：

| 层次 | 路径 | 职责与隔离边界 |
|---|---|---|
| **HAL 抽象层** | `src/yacut/hal/renderer.hpp` | 零平台头复用：`IGpuContext`、`IColorConvertRenderer`、`ICompositorRenderer`、`ICustomShaderRenderer`、`IRenderer` 与 `PixelFormat::yuv420p` |
| **渲染求值层** | `src/yacut/editor/render_node_evaluator.{hpp,cpp}` | 按 `RenderPlan` 节点执行 `ColorNormalizeOp`（GPU 色转/朝向归一化）与 `CompositorOp`（多轨合成），两者严格分离 |
| **Editor 管线层** | `src/yacut/editor/video_pipeline.cpp` | 运行时按 `renderer_.color_convert_renderer()` 自动选择 GPU 直出路径或 CPU 兜底路径 |
| **Apple 共享层** | `src/yacut/platform/apple/` & `macos/` | **零改动**：macOS / iOS 继续独享 Metal + `CAMetalLayer` + VideoToolbox，绝不引入 Vulkan 依赖 |
| **Vulkan 共享层** | `src/yacut/platform/vulkan/` | **非 Apple 平台共用**（Windows / Linux / Android / 鸿蒙），核心渲染与着色器逻辑平台无关，仅加载器、平台 Surface 创建与外部显存互操作使用轻量平台宏隔离：<br>- `vulkan_loader.{hpp,cpp}`：启用 `VK_NO_PROTOTYPES`，运行期动态加载 `vulkan-1.dll`（Win32 下引入 `<windows.h>`）/ `libvulkan.so`（Android 优先，回退 `libvulkan.so.1`）/ `libvulkan.so.1`（Linux 优先，回退 `libvulkan.so`）并解析全局/实例/设备函数指针（Android 下启用 `VK_USE_PLATFORM_ANDROID_KHR` 解析 `vkCreateAndroidSurfaceKHR`）；<br>- `shaders/*.vert, *.frag, *.comp`（含 `color_convert_yuva.frag`、`compose_blend.frag`、`readback.comp`、`custom_fullscreen.vert` 等）：GLSL 450 源码，构建期由 `glslangValidator -V --target-env vulkan1.1 --target-env spirv1.3` 锁定版本编译为 SPIR-V C 头文件；<br>- `vulkan_gpu_context.{hpp,cpp}`、`vulkan_resources.cpp`、`vulkan_upload_pool.cpp`、`vulkan_external_memory.cpp`、`vulkan_readback.cpp`：实现 `hal::IGpuContext`（`VkInstance`、`VkPhysicalDevice`、`VkDevice`、`VkQueue`、专属 1 线程 GPU 提交 `SerialExecutor`、纹理池、Staging 上传、Android 启用 SwapChain 时自动协商 `VK_KHR_surface` + `VK_KHR_android_surface`、Windows `VK_KHR_external_memory_win32` 与 Linux `VK_EXT_external_memory_dma_buf` 外部显存导入、GPU Compute `readback.comp` 回读与 `export_platform_buffer`、同步 Fence）；<br>- `vulkan_renderer.{hpp,cpp}`：实现 `hal::IRenderer`（能力入口）与 `hal::ICompositorRenderer` / `hal::IColorConvertRenderer` / `hal::ICustomShaderRenderer`，具体 GPU 工作分在 `vulkan_compositor_renderer.cpp`、`vulkan_color_convert_renderer.cpp` 与 `vulkan_custom_shader_renderer.cpp`（动态 `VkDescriptorSetLayout` / `VkPipeline`、静态与内置占位纹理、3D LUT `sampler3D`、每帧可重置描述符池与 UBO 缓冲）；<br>- `vulkan_swapchain.{hpp,cpp}`：平台无关 SwapChain 呈现器，提供 `create_android_surface()` / `destroy_surface()` 辅助并接收外部平台壳创建的不透明 `VkSurfaceKHR` 句柄，支持 SDR（`SRGB_NONLINEAR_KHR`）、HDR10（`A2B10G10R10_UNORM` + `HDR10_ST2084_EXT` + `VK_EXT_hdr_metadata`）与 scRGB（`R16G16B16A16_SFLOAT` + `EXTENDED_SRGB_LINEAR_EXT`），完成黑边等比缩放、显示器色域/3D LUT 映射与透明 UI/Post-ODT 字幕叠层混合。 |
| **Windows 窗口与色彩层** | `src/yacut/platform/windows/` | 集中封装 Win32 / DXGI / WIC / WCS 平台接口：<br>- `win32_display_color.{hpp,cpp}`：检测窗口所在显示器是否开启 Win11 ACM/HDR，未开启时优先经 WCS/ICM 构建 33³ 3D LUT，不可用时回退 `IDXGIOutput6` 原生色域坐标或 ICC 解析计算线性光 `sRGB → Display` 3×3 色域矩阵；<br>- `win32_window.{hpp,cpp}`：通过 `vkCreateWin32SurfaceKHR` 为 `HWND` 创建 `VkSurfaceKHR`，挂载 `VulkanSwapchain` GPU 直出上屏，并把左上角叠层与底部进度条合成进同一 Present Pass（保留 GDI CPU 兜底路径）；<br>- `win32_surface.{hpp,cpp}`：默认优先启用 `VulkanRenderer`，无 Vulkan 环境自动回退 `DesktopCpuRenderer`；<br>- `wic_image_decoder.cpp`：读取图片内嵌 ICC Profile，经 `IWICColorTransform` 转换至统一 sRGB 工作空间。 |
| **Android 窗口与上屏层（已落地）** | `src/yacut/platform/android/` + `proj/Android/` | 集中封装 Android API 26+ 原生呈现与移动 SDK 交付：<br>- `android_video_surface.{hpp,cpp}`：持有 `ANativeWindow*`（内部 `ANativeWindow_acquire`/`release`），经 `attach_renderer()` 共享编辑器 `VulkanGpuContext`，调用 `vulkan::create_android_surface()` 创建 `VkSurfaceKHR` 并挂载 `VulkanSwapchain` 实现零回读上屏与 Post-ODT 字幕叠层；无 Vulkan 或创建失败时自动回落 `ANativeWindow_lock` / `unlockAndPost`（`WINDOW_FORMAT_RGBA_8888`）；`replace_window()` / `detach_window()` / `set_backgrounded()` 同步持有 `submit_mutex` 保障 `SurfaceHolder.surfaceDestroyed` 零 UAF；<br>- `android_backends.{hpp,cpp}`：向 `BackendRegistry` 注册 `VulkanRenderer`（乐观协商 `VK_KHR_surface` / `VK_KHR_android_surface` / `VK_EXT_swapchain_colorspace`，不支持时平滑回落 `CpuRenderer`）、`AAudioOutput`、`MediaCodecVideoDecoder` 与 `MediaCodecVideoEncoder`；<br>- 上层通过 [proj/Android/](../proj/Android/README.md)（`:yacut-sdk` Kotlin/JNI AAR + `:app` Jetpack Compose 预览 App，NDK `28.2.13676358`、CMake `3.31.6`、`minSdk=26`/`compileSdk=35`、`arm64-v8a` `-Wl,-z,max-page-size=16384`）集成交付。 |

---

## 2. 管线拓扑与执行器模型

```text
[片段 A] ClipDecodeOp (ClipDecoder → NV12 / YUV420P)
           → ColorNormalizeOp (经 VulkanGpuContext Staging 上传 R8/RG8 平面纹理，按 1.5 B/px 上传；单轨 Vulkan Pass：硬件双线性色度采样 + Range/Matrix + 线性光 Primaries 3×3 + 朝向/SAR 归一化 → BGRA8/RGBA8 工作空间纹理)
           → [可选：EffectOp（已实现，执行 `.yafx` 特效包）/ MaskApplyOp（IR 预留，当前透传）]
           ┐
           ├──► TransitionOp / CompositorOp（多轨工作空间纹理 4×4 Transform + Opacity + 全部 6 种混合模式：source_over/add/multiply/screen/overlay/soft_light）
           ┘
[片段 B] ...
           │
           ▼
     PreviewSink → VulkanSwapchain（支持 SDR `SRGB_NONLINEAR_KHR`、HDR10 `A2B10G10R10_UNORM + HDR10_ST2084_EXT` 与 scRGB `R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR_EXT` + 显示器 33³ 3D LUT / 色域修正 + UI 叠层混合，避免 CPU 回读上屏）
     ExportSink  → GPU Compute 回读（`readback.comp` 输出 `BGRA8`/`RGBA8`/`NV12`/`P010`）或零拷贝 `export_platform_buffer` 进编码器
```

### 执行器、安全拆除与运行时容错
1. **专属 1 线程 GPU 提交执行器**：`VulkanGpuContext` 内持独立 1 线程 `ThreadPoolExecutor(1, "yacut-vk-gpu")` + `SerialExecutor`，与通用 CPU `pool` 物理隔离，满足 Vulkan `VkQueue` / `VkCommandPool` 单线程亲和契约，单线程提交且不被软解/倒放饿死。
2. **D17 纹理池隔离**：严格按 `(TextureKind, PixelFormat, width, height)` 分池，禁止混池；载荷结构体 `VulkanTextureStorage` 公有继承 `hal::GpuTexture`，通过 `BufferTraits::reset` 归还时清理 `FrameRef owner`。
3. **安全拆除顺序**：停播排空在途协程 → `on_pipeline_destroy()` 调用 `vkDeviceWaitIdle` + 释放 SwapChain 与纹理池 → 拆管线 → 销毁 `VkDevice` / `VkInstance`。
4. **`VulkanSwapchain` `0×0` 最小化静默跳过**：
   - `present_locked()` 在 `viewport_width == 0 || viewport_height == 0` 时直接返回成功；
   - `rebuild_swapchain()` 在销毁旧对象之前先查询 `vkGetPhysicalDeviceSurfaceCapabilitiesKHR`：若计算出的 `target_extent` 任一维为 `0`（窗口最小化），直接返回 `RebuildResult{{}, /*skipped_minimized=*/true}` 静默跳帧，**严禁先销毁已有 `VkSwapchainKHR` 与呈现 `VkPipeline`**；若 `vkAcquireNextImageKHR` 重建后仍返回 `VK_ERROR_OUT_OF_DATE_KHR` 且表面能力 `currentExtent` 为 `0`，同样静默跳过而非报错。
5. **显式 `surface_lost` / `device_lost` 错误映射**：
   - `VulkanSwapchain::Impl::map_vk_error()` 将 `VK_ERROR_SURFACE_LOST_KHR` 映射为 `core::ErrorCode::surface_lost`，将 `VK_ERROR_DEVICE_LOST` 映射为 `core::ErrorCode::device_lost` 并同步调用 `VulkanGpuContext::mark_device_lost()` 记录该 `VkDevice` 失活；
   - 完整覆盖呈现与同步全链路：SwapChain 重建（`vkGetPhysicalDeviceSurfaceCapabilitiesKHR` / `vkGetPhysicalDeviceSurfaceFormatsKHR` / `vkGetPhysicalDeviceSurfacePresentModesKHR` / `vkDeviceWaitIdle` / `vkCreateSwapchainKHR` / `vkGetSwapchainImagesKHR` / `vkCreateRenderPass` / `vkCreateGraphicsPipelines` / `vkCreateImageView` / `vkCreateFramebuffer`）、帧获取（`vkAcquireNextImageKHR`）、命令录制/提交与呈现（`vkBeginCommandBuffer` / `vkEndCommandBuffer` / `vkResetFences` / `vkQueueSubmit` / `vkQueuePresentKHR`）、围栏等待（`vkWaitForFences` / `wait_upload_fence_locked()`），以及 `VulkanGpuContext` 中的队列提交（`submit_locked()`）、时间线信号量等待（`wait_timeline()` 中的 `vkWaitSemaphores`）、后台围栏监听线程（`watcher_loop()` 中的 `vkWaitForFences`）与 `import_texture()` / `readback()` / `export_platform_buffer()` 入口（检测到 `device_lost()` 时统一返回 `core::ErrorCode::device_lost`），确保上层能准确派发 `RuntimeEventKind::surface_lost` / `device_lost` 执行热替换或渲染器重建。
6. **非阻塞缓存裁剪（`VulkanRenderer::trim_caches()` 与 `VulkanGpuContext::trim_caches()`）**：
   - `VulkanRenderer::trim_caches()` 先在 `slot_mutex` 下释放空闲命令槽 `free_slots` 的临时映射 UBO 缓冲（`vk_destroy_mapped_buffer`），再委托 `VulkanGpuContext::trim_caches()`；
   - `VulkanGpuContext::trim_caches()` 按三阶段安全裁剪：
     1. 对 `upload_slots` 以 `timeout = 0` 非阻塞轮询 `vkWaitForFences`（遇 `VK_ERROR_DEVICE_LOST` 标记失活），销毁已完成上传槽的 staging 缓冲并在锁外释放 `held_target` 帧引用，绝不影响在途上传；
     2. 仅裁剪 `pools` 与 `imported_external_pool` 中的空闲保留槽位（`clear_retained()`），在途纹理受 `BufferHandle` 引用计数保活；
     3. 在 `readback_mutex` 保护下裁剪 `exported_platform_pool` 空闲槽位与 `readback_slots` 的空闲 staging / device 缓冲。

---

## 3. Windows 色彩管理全链路

1. **视频解码 → 工作空间**：由跨平台 `VideoPipeline` + `ffmpeg/color_mapping.hpp` 传递容器/VUI 元数据，`VulkanRenderer::render()`（色彩转换重载）在 Shader 内以与 `MetalRenderer` 和 CPU SIMD 色彩转换一致的精度完成 Range / Matrix / 线性光 Primaries 3×3（BT.709 / BT.601 / Display P3 / BT.2020 → BT.709 sRGB）。
2. **静态图片 → 工作空间**：`WicImageDecoder` 通过 `IWICBitmapFrameDecode::GetColorContexts()` + `IWICColorTransform` 将内嵌 Display P3 / AdobeRGB 等 ICC Profile 转换到标准 sRGB，消除静态图偏灰/偏色。
3. **工作空间 → Windows 显示器上屏**：
   - `VulkanSwapchain` 支持按显示器与工作空间动态协商：SDR 模式使用 `VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`；HDR 模式支持 **HDR10**（`VK_FORMAT_A2B10G10R10_UNORM_PACK32` + `VK_COLOR_SPACE_HDR10_ST2084_EXT` + `VK_EXT_hdr_metadata`）与 **scRGB**（`VK_FORMAT_R16G16B16A16_SFLOAT` + `VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT`）；
   - `win32_display_color` 按当前 `HMONITOR` 查询 `DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO`：
     - 若系统已开启 **Win11 ACM 或 HDR**（`advancedColorEnabled == TRUE`），由 DWM 负责广色域/HDR 合成，SDR 路径走单位阵避免二次压缩，HDR 路径按上述 HDR10/scRGB SwapChain 直通；
     - 若处于 **普通 SDR 模式**（Win10 或未开 ACM 的 Win11），优先通过 Windows WCS/ICM 构建 **33³ 3D LUT** 传入 Present Shader（彻底覆盖广色域与非线性校色曲线），不可用时回退至 `IDXGIOutput6::GetDesc1()` 原生三原色或 ICC 解析计算线性光 `sRGB → Display` 3×3 矩阵；
     - 响应 `WM_DISPLAYCHANGE` 与跨屏移动动态刷新目标显示器色彩校准状态。

---

## 4. 分阶段交付

- **Phase 1**：`platform/vulkan/` 核心实现（GLSL 450 → SPIR-V 构建集成、`VulkanGpuContext`、`VulkanRenderer`、`VulkanSwapchain`）+ `vulkan_renderer_test.cpp` 单元测试（对标 `metal_renderer_test.cpp` 全量像素精度与多轨混合验证）。
- **Phase 2**：`platform/windows/` 接入 `VulkanRenderer` + Win32 `VkSurfaceKHR` GPU 直出上屏 + 叠层/进度条无闪烁合成 + `win32_display_color` 广色域修正 + `WicImageDecoder` ICC→sRGB 转换与单测。
- **Phase 3（外部显存零拷贝、Post-ODT 字幕与多端复用）**：
  - Windows `D3D11VA ↔ Vulkan`（`VK_KHR_external_memory_win32`）与 Linux `VA-API DMA-BUF ↔ Vulkan`（`VK_EXT_external_memory_dma_buf`）均已在 `vulkan_external_memory.cpp`、`vulkan_gpu_context.cpp` 与 `vulkan_readback.cpp` 中落地（不可用时自动无缝回退 CPU 路径）；
  - **Post-ODT 字幕叠加**：`present.frag` 与 `readback.comp` 均已支持在 ODT 之后、TPDF 抖动/ICC LUT 之前按线性显示光（`reference_white_nits`）融合 `SubtitleOverlayDesc`；`VulkanSwapchain` 通过 `last_subtitle` 缓存与 `retired_planes` 延迟回收消除 UI 定时重绘频闪及切句 `vkDeviceWaitIdle` 停顿，`represent_overlay()` 在窗口缩放时自动重算 `aspect_fit` 矩形。
- **Phase 4（Android 原生 Vulkan 上屏与移动端交付，已落地）**：
  - `vulkan_loader.{hpp,cpp}` 适配 Android `libvulkan.so` 动态加载与 `vkCreateAndroidSurfaceKHR`，`vulkan_gpu_context.cpp` 自动按需协商 `VK_KHR_android_surface`，`vulkan_swapchain.{hpp,cpp}` 提供 `create_android_surface()` / `destroy_surface()`；
  - `platform/android/android_video_surface.{hpp,cpp}` 直接复用共享 `platform/vulkan/` 管线完成零回读上屏与 Post-ODT 字幕叠层（无 Vulkan 设备自动回落 `ANativeWindow_lock` RGBA8），并经 `proj/Android/`（`:yacut-sdk` AAR + `:app` APK，含 `PerfMetricsOverlay.kt` 展示 `render.present` / `audio.output` 等 `YACutPerfMetric` 指标）完整交付；
  - Android `AHardwareBuffer` 外部显存零拷贝导入（`VK_ANDROID_external_memory_android_hardware_buffer`）以及 Linux 桌面 / 鸿蒙窗口壳留作后续演进规划。
