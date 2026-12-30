# 并行执行计划 B：裁剪版 Skia 预编译构建、`yacut::vector` 隔离层与替换 ThorVG 实现规范

> **状态**：执行规范定稿（Swarm 并行任务 B）  
> **关联文档**：[fframes_and_skia_vector_research.md](./fframes_and_skia_vector_research.md) · [apple_metal_design.md](./apple_metal_design.md) · [vulkan_design.md](./vulkan_design.md) · [subtitle_and_font_design.md](./subtitle_and_font_design.md)

---

## 1. 任务目标与并行隔离红线（File Ownership）

**核心目标**：建立可复现的极致裁剪版 Google Skia 预编译工具链，新增 100% 隐藏 Skia 头文件的内部模块 `src/yacut/vector/`（含 SVG `<style>` CSS 预展开器、`SkSVGDOM`、`Skottie`、完整 `COLRv0/v1` 彩色字形光栅化），在 Metal 与 Vulkan 后端落地零拷贝共享 GPU 上下文的 `hal::IVectorRenderer`（`WrapBackendTexture` 直画 `RGBA16F` / `BGRA8`），并全量替换及物理移除 `third_party/thorvg/`。

### Swarm 三路并行文件边界契约（严禁越界）

- **本任务独占修改 / 新增范围**：
  - `scripts/skia/*`（新增构建与拉取工具链）
  - `third_party/skia/*`（新增 CMake 包装与许可证；物理删除 `third_party/thorvg/`）
  - `src/yacut/vector/*`（新增 Pimpl 矢量核心子库）
  - `src/yacut/pipeline/svg_image_decoder.{hpp,cpp}`、`src/yacut/pipeline/lottie_decoder.{hpp,cpp}`、`src/yacut/pipeline/CMakeLists.txt`（并删除 `src/yacut/pipeline/thorvg_init.hpp`）
  - `src/yacut/text/glyph_raster_cache.cpp`、`src/yacut/text/CMakeLists.txt`
  - `src/yacut/platform/apple/metal_vector_renderer.mm`（新增）
  - `src/yacut/platform/vulkan/vulkan_vector_renderer.cpp`（新增）
  - `tests/unit/skia_vector_renderer_test.cpp`（新增）
- **严禁触碰（归属任务 A / 任务 C）**：
  - 严禁修改 `src/yacut/core/*`、`src/yacut/draft/*`、`src/yacut/effect/*`、`src/yacut/editor/*`、`src/yacut/cli/*`。
- **共享薄胶水文件操作约定（最小精准修改）**：
  - `src/yacut/hal/renderer.hpp`、`src/yacut/platform/apple/{CMakeLists.txt, metal_renderer.hpp, metal_renderer.mm}`、`src/yacut/platform/vulkan/{CMakeLists.txt, vulkan_renderer.hpp, vulkan_renderer.cpp}`：仅在末尾追加 `IVectorRenderer` / `vector_renderer()` 并在 `trim_caches()` / `reset_pools()` 中挂接矢量缓存清理钩子；
  - 根 `CMakeLists.txt`、`src/yacut/CMakeLists.txt`、`cmake/Packaging.cmake`、`scripts/package/generate-notices.py`、`.gitignore`：仅将 `thorvg` 精确替换为 `skia` / `yacut_vector`（注意任务 C 也会在根 `CMakeLists.txt` 与 `Packaging.cmake` 追加 `glslang`/`spirv_cross`，保持行级整洁不重排无关块）。

---

## 2. 目录放置规范与防符号冲突 `args.gn` 裁剪配方

### 2.1 目录拓扑（严禁将 `.a/.lib` 或 Skia 源码树提交入 Git）

```text
YACut-cli/
├── .gitignore                                # 追加 third_party/skia/src/ 与 third_party/skia/prebuilt/
├── scripts/skia/
│   ├── skia_version.json                     # 锁定 Skia 官方稳定分支 commit SHA（如 chrome/m132+）
│   ├── build_skia.py                         # 自动拉取指定 commit、写入 args.gn、ninja 编译并归并单文件静态库
│   ├── fetch_skia.py                         # 预留从 Release 拉取并校验 SHA-256 至 prebuilt/<triplet>/
│   └── args/                                 # 六端 GN 参数模板（macos/ios/linux/windows/android/ohos）
├── third_party/skia/
│   ├── CMakeLists.txt                        # 定义 yacut_skia (ALIAS yacut::skia)，支持 -DYACUT_SKIA_ROOT 覆盖
│   ├── LICENSE                               # Skia BSD-3-Clause 许可证文本
│   ├── LICENSE-expat                         # libexpat MIT 许可证文本
│   └── prebuilt/<triplet>/                   # [Git 忽略]
│       ├── include/                          # 提取的精简头文件（include/ + modules/{svg,skottie,sksg,skresources}/include）
│       └── lib/libyacut_skia.a               # 合并后的单一静态库（Windows MSVC 为 yacut_skia.lib）
└── src/yacut/vector/
    ├── CMakeLists.txt                        # 静态子库 yacut_vector (ALIAS yacut::vector)
    ├── svg_style_inliner.{hpp,cpp}           # 纯 C++ <style> CSS 选择器属性内联预展开器
    ├── svg_document.{hpp,cpp}                # Pimpl 封装 SkSVGDOM
    ├── lottie_animation.{hpp,cpp}            # Pimpl 封装 skottie::Animation
    ├── colr_glyph.{hpp,cpp}                  # Pimpl 封装彩色字体 COLRv0/v1 字形光栅化
    ├── vector_scene.{hpp,cpp}                # Pimpl 封装 SkPicture / 画布绘制载荷
    └── skia_interop_internal.hpp             # 仅供 platform/{apple,vulkan} 包含的内部 SkCanvas* 桥接头
```

### 2.2 `args.gn` 黄金裁剪基线（守住 ~4–6.5 MB 体积与零符号冲突）

1. **启用项**：
   - `is_official_build = true`、`is_debug = false`、`is_component_build = false`
   - `skia_enable_ganesh = true`（Apple 开启 `skia_use_metal = true`，非 Apple 开启 `skia_use_vulkan = true`）
   - `skia_enable_svg = true`、`skia_use_expat = true`、`skia_use_system_expat = false`
   - `skia_enable_skottie = true`
2. **强制关闭项（削减 15+ MB 膨胀并规避 HarfBuzz/ICU 冲突）**：
   - `skia_use_harfbuzz = false`、`skia_use_icu = false`、`skia_enable_skparagraph = false`
   - `skia_use_pdf = false`、`skia_enable_skXPS = false`
   - `skia_use_gl = false`、`skia_use_dawn = false`、`skia_use_angle = false`
   - `skia_use_libpng_decode = false`、`skia_use_libpng_encode = false`、`skia_use_libjpeg_turbo_decode = false`、`skia_use_libjpeg_turbo_encode = false`、`skia_use_libwebp_decode = false`、`skia_use_libwebp_encode = false`、`skia_use_wuffs = false`、`skia_use_dng_sdk = false`、`skia_use_piex = false`
   - `skia_enable_tools = false`
3. **FreeType & Zlib 零重复符号铁律**：
   - Apple（走 CoreText）与 Windows（走 DirectWrite）：`skia_use_freetype = false`；
   - Linux / Android / OHOS：`skia_use_freetype = true` + `skia_use_system_freetype2 = true`，将编译头文件指向主仓 `third_party/freetype/include`，不把 FreeType `.o` 归档进 `libyacut_skia.a`（最终链接主仓 `yacut_freetype`）；
   - POSIX / Apple / Android / OHOS：`skia_use_ zlib = true` + `skia_use_system_zlib = true`（链接系统 `libz`，与 FFmpeg 一致）。
4. **单静态库归并**：
   - `build_skia.py` 调用 `ninja` 编译 `skia`、`svg`、`skottie`（及其内部依赖 `sksg` / `skresources` / `expat`）后，使用 `libtool -static`（macOS/iOS）或 `llvm-ar`（Linux/Android/OHOS）将全部所需静态库合并为单一文件 `libyacut_skia.a`，防止静态链接循环引用或漏包。

---

## 3. 核心模块与 GPU 零拷贝桥接规格

### 3.1 `src/yacut/vector/`（对外零 `<Sk*.h>` 暴露）
- 所有 `src/yacut/vector/*.hpp` 公开头严禁 `#include` 任何 Skia 头文件（保障主仓增量编译速度与 Windows Debug/ASan STL ABI 隔离）。
- **SVG `<style>` 属性内联预展开器（`svg_style_inliner`）**：
  - 在喂给 `SkSVGDOM` 前，解析 `<style>...</style>` 中的基础选择器（`tag`、`.class`、`#id` 及逗号并列选择器），将 `fill`、`stroke`、`stroke-width`、`stroke-linecap`、`stroke-linejoin`、`stroke-dasharray`、`stroke-dashoffset`、`opacity`、`fill-opacity`、`stroke-opacity`、`stop-color` 等样式拍平为元素属性（不覆盖元素已有的更高优先级内联 `style="..."`），彻底解决 Figma / Illustrator 导出 SVG 在 `SkSVGDOM` 下丢失 CSS 颜色的问题。
- **`COLRv0/v1` 字形光栅化（`colr_glyph`）**：
  - 替代 `glyph_raster_cache.cpp` 原 `rasterize_colr_thorvg`：利用 Skia `SkTypeface`（从字体字节/流构造或缓存）在 `SkSurface::MakeRaster` 上光栅化指定 `glyph_id`（支持可变字体轴坐标与完整 `COLRv1` 渐变/混合树），若当前平台 `SkFontMgr` 对内存字体有开销则按字体 Face ID 做线程安全 `SkTypeface` 缓存。

### 3.2 HAL `IVectorRenderer` 与 Metal / Vulkan 零拷贝实现
- **`src/yacut/hal/renderer.hpp`**：
  ```cpp
  struct VectorRenderRequest {
    // 不透明矢量绘制场景或回调载荷（由 yacut::vector 构造，内部在 SkCanvas 上执行绘制）。
    std::shared_ptr<const void> scene;
    float source_width = 0.0F;
    float source_height = 0.0F;
    TextureDescriptor output;
    ColorInfo output_color;
    bool clear_transparent = true;
    std::chrono::nanoseconds pts{0};
    std::uint64_t epoch = 0;
  };

  class IVectorRenderer {
   public:
    IVectorRenderer() = default;
    IVectorRenderer(const IVectorRenderer&) = delete;
    IVectorRenderer& operator=(const IVectorRenderer&) = delete;
    virtual ~IVectorRenderer() = default;

    virtual core::Task<core::Expected<RenderResult>> render(const VectorRenderRequest& request,
                                                            const core::VideoToken& token) = 0;
  };
  ```
- **Apple Metal（`src/yacut/platform/apple/metal_vector_renderer.mm`）**：
  - 严格运行在 `MetalGpuContext::executor()` 单线程 `SerialExecutor` 上；
  - 通过 `MetalGpuContext::native_device()`（`id<MTLDevice>`）与 `native_command_queue()`（`id<MTLCommandQueue>`）懒创建 `GrDirectContexts::MakeMetal`；
  - 从 `context_.texture_pool(request.output)` 获取目标纹理（支持 `PixelFormat::rgba16f` 绑定 `kRGBA_F16_SkColorType` + `SkColorSpace::MakeSRGBLinear()`，以及 `PixelFormat::bgra8` / `rgba8`），通过 `GrBackendTextures::MakeMtl` + `SkSurfaces::WrapBackendTexture` 零拷贝包装为 `SkSurface`；
  - 绘制完成后调用 `grContext->flushAndSubmit(surface.get(), GrSyncCpu::kNo)`，并在同一队列提交一个轻量 `MTLCommandBuffer` 推进 `MTLSharedEvent` timeline fence（对齐 `MetalRenderer` 的 D14 异步完成信号契约！）；
  - 在 `MetalRenderer::trim_caches()` 调用 `grContext->purgeUnlockedResources(false)`，在 `reset_pools()` / 析构前调用 `grContext->freeGpuResources()`。
- **Vulkan（`src/yacut/platform/vulkan/vulkan_vector_renderer.cpp`）**：
  - 严格运行在 `VulkanGpuContext::executor()` 单线程队列上；
  - 使用 `VulkanGpuContext` 内部 `VkInstance / VkPhysicalDevice / VkDevice / VkQueue` 及 `get_instance_proc_addr` 动态函数指针构造 `GrVkBackendContext` + `GrDirectContexts::MakeVulkan`（零静态 `libvulkan` 链接，保持 `VK_NO_PROTOTYPES`）；
  - 在 `WrapBackendTexture` 前后使用 `skgpu::MutableTextureStates::MakeVulkan` 显式同步 `VkImageLayout`，确保出站纹理严格处于下游 `CompositorOp` / `EffectOp` 预期的采样布局（`VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`）。

---

## 4. 分步执行与验收清单

1. **Step 1（本机裁剪编译 Skia）**：编写 `scripts/skia/` 并在当前开发机执行 `python3 scripts/skia/build_skia.py`，生成预编译包至 `third_party/skia/prebuilt/<host-triplet>/`，核验 `libyacut_skia.a` 体积与符号表；
2. **Step 2（`third_party/skia` CMake 与 `yacut::vector`）**：建立 CMake 目标（若宿主机尚未拉取 Skia 预编译包则给出清晰 `FATAL_ERROR` 指引运行 `scripts/skia/build_skia.py` 或 `fetch_skia.py`），实现 `svg_style_inliner`、`svg_document`、`lottie_animation`、`colr_glyph`、`vector_scene`；
3. **Step 3（替换 3 处 ThorVG 并移除旧库）**：迁移 `svg_image_decoder.cpp`、`lottie_decoder.cpp`、`glyph_raster_cache.cpp`，删除 `thorvg_init.hpp` 与 `third_party/thorvg/`，更新 `CMakeLists.txt`、`Packaging.cmake`、`generate-notices.py`；
4. **Step 4（落地 GPU `IVectorRenderer`）**：实现 `metal_vector_renderer.mm` 与 `vulkan_vector_renderer.cpp`（在当前 macOS 环境完整编译并实跑 Metal GPU 单测；同步校验 `vulkan_vector_renderer.cpp` 语法与接口完整性）；
5. **Step 5（单测与基准验收）**：
   - 新增 `tests/unit/skia_vector_renderer_test.cpp`：测试含 `<style>.cls{}</style>` 的复杂 SVG 解析、Skottie 动画多帧随机跳帧确定性、GPU `IVectorRenderer` 直画 `RGBA16F`（验证 `SkColor4f{2.5f, 1.2f, 0.5f, 1.0f}` 超白 HDR 像素回读 `> 1.0` 不截断）、与 `CompositorOp` 零拷贝合成、`trim_caches()` 安全释放；
   - 全量跑通 `ctest --output-on-failure`（含既有 `font_infra_smoke_test`、草稿资产与图片/Lottie 测试），`grep` 确认源码零 `thorvg` 残留，在独立分支提交清晰 Commit。
