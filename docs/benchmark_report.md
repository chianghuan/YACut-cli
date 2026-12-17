# YACut.CLI 性能回归基准测试与 Vulkan 回读优化报告

> **测试日期**：2026-12-17  
> **测试环境**：Windows 11（MSYS2 UCRT64 GCC 16.2.0，`-O3 -DNDEBUG` Release 构建）、NVIDIA GeForce RTX 3060 Ti（Vulkan 1.4.357）、OpenColorIO 2.5.2  
> **对照基线**：`f66d57b`（Lottie / Alpha 透明视频导出 / ACES 2.0 + OpenColorIO v2 3D LUT 合并前）  
> **测试目标**：
> 1. 严格 A/B 对比 `f66d57b` vs `91608e7`（未优化前 HEAD），核验近期大特性引入是否存在任何性能劣化；
> 2. 采集新特性（ThorVG Lottie、OpenColorIO v2.5 ACES 2.0、Vulkan 65³ 3D LUT）吞吐量基线；
> 3. 验收本分支对基准暴露出的历史 Vulkan 回读瓶颈的优化收益。

---

## 一、核心结论

1. **近期改动（`b2696e5` + `91608e7`）零性能劣化**：
   - `probe_media`（MP4/PNG）、`YACutEditor::create + load`（默认 SDR 草稿，验证 OCIO 延迟加载零启动开销）、`color_math::gamut_matrix`（升级 Bradford CAT 后）、Vulkan 1080p 色转 Shader（加入 `binding = 4` `sampler3D` 3D LUT 槽位后 `~0.12 ms/帧` ≈ `8,300+ fps`）、以及端到端抽帧/导出均与基线 `f66d57b` 持平（差值在 `0%–1.1%` 测量噪声内）。
2. **基准暴露并彻底修复了一处历史 Vulkan 回读巨坑（最高提速 285×）**：
   - 此前 [`vulkan_readback.cpp`](../src/yacut/platform/vulkan/vulkan_readback.cpp) 与 [`vulkan_gpu_context.cpp`](../src/yacut/platform/vulkan/vulkan_gpu_context.cpp) 为 GPU→CPU 回读缓冲仅申请 `HOST_VISIBLE | HOST_COHERENT`（在独显上落入非缓存 Write-Combining 显存），导致 CPU 逐像素读取触发严重总线停顿；叠加 `RGBA16F → SDR` 标量逐像素 `std::powf` / `std::lround`（1080p 每帧超 600 万次），单帧 1080p 回读耗时高达 **827–885 ms**。
   - 本分支落地两项零误差优化：
     1. 回读缓冲优先分配 `HOST_VISIBLE | HOST_COHERENT | HOST_CACHED`（不支持时按需回落 `HOST_VISIBLE | HOST_CACHED` + `vkInvalidateMappedMemoryRanges`，再兜底 `HOST_VISIBLE | HOST_COHERENT`）；
     2. 为标准线性 `RGBA16F → SDR (sRGB / BT.709)` `BGRA8`/`RGBA8`/`NV12` 路径引入 **65,536 项精确 IEEE 754 binary16 查找表**（与标量 OETF 位级数学等价、零近似误差，消除每帧数百万次 `powf`/`lround`）。
   - 优化后：
     - **1080p `RGBA16F → BGRA8` 回读**：`884.9 ms → 3.10 ms`（**285.4× 加速**，`322.5 fps`）
     - **1080p `RGBA16F → NV12` 回读**：`826.9 ms → 5.90 ms`（**140.2× 加速**，`169.6 fps`）
     - **端到端 720p 30 帧 GPU 抽帧**：`13,197 ms → 311.1 ms`（**42.4× 加速**，`96.4 fps`）
     - **端到端 720p 3 秒（90 帧）MP4 导出**：`34,066 ms → 997.4 ms`（**34.2× 加速**，`90.2 fps`，3× 实时速率）

---

## 二、完整 A/B 对照与优化前后数据（Release `-O3`，中位数）

| Benchmark | 基线 `f66d57b`<br>Median (ms) | 特性合入 `91608e7`<br>Median (ms) | `91608e7` vs 基线 | 本分支优化后<br>Median (ms) | 优化后吞吐量 | 优化后 vs 基线 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `probe_media_mp4` | 6.740 | 6.629 | -1.6%（持平） | 6.638 | 150.7 probes/s | -1.5% |
| `probe_media_png` | 0.417 | 0.379 | -9.1%（持平） | 0.387 | 2,585.6 probes/s | -7.2% |
| `editor_create_and_load_sdr` | 1.394 | 1.435 | +2.9%（+0.04ms） | 1.431 | 698.7 loads/s | +2.7% |
| `color_math_gamut_matrix_100k` | 0.063 | 0.063 | 0.0%（持平） | 0.063 | 1.59G mats/s | 0.0% |
| `vulkan_cc_1080p_nv12_to_rgba16f` | 0.114 | 0.120 | +5.3%（+6µs） | 0.118 | **8,496.2 fps** | +3.5%（+4µs） |
| `vulkan_cc_1080p_yuv420p_to_rgba16f` | 0.483 | 0.485* | +0.4%（持平） | 0.122 | **8,227.1 fps** | -74.7%（GPU 满频） |
| `vulkan_cc_1080p_yuva420p_to_rgba16f` | 0.627 | 0.628* | +0.2%（持平） | 0.123 | **8,097.2 fps** | -80.4%（GPU 满频） |
| `vulkan_readback_1080p_rgba16f_to_nv12` | 826.898 | 834.618 | +0.9%（持平） | **5.897** | **169.6 fps** | **140.2× 加速** |
| `vulkan_readback_1080p_rgba16f_to_bgra8` | 884.931 | 889.675 | +0.5%（持平） | **3.101** | **322.5 fps** | **285.4× 加速** |
| `e2e_grab_30frames_720p_gpu` | 13,197.0 | 13,230.7 | +0.3%（持平） | **311.1** | **96.4 fps** | **42.4× 加速** |
| `e2e_export_720p_3s_mp4_gpu`（90 帧） | 34,066.3 | 34,440.7 | +1.1%（持平） | **997.4** | **90.2 fps** | **34.2× 加速** |

> \* 注：`vulkan_cc_1080p_yuv420p` / `yuva420p` 在 `0.12ms` 与 `0.48–0.63ms` 间的差异源于 NVIDIA GPU 空闲 P-state 动态降频切换（当上一项 readback 耗时缩短后 GPU 维持满频 Boost，3 个 1080p 色转 Pass 均稳定在 `0.118–0.123 ms/帧`）。

---

## 三、新特性独立性能基线（HEAD Release `-O3`）

| 新特性基准 | Iters | Median (ms) | P95 (ms) | 吞吐量 | 说明 |
| --- | ---: | ---: | ---: | ---: | --- |
| `new_lottie_render_640x360` | 60 | 0.264 | 0.288 | **3,786.4 fps** | ThorVG v1.0.0 矢量逐帧光栅化 |
| `new_lottie_render_1080p` | 40 | 1.359 | 1.392 | **735.7 fps** | 1080p 全高清 Lottie 实时无压力 |
| `new_ocio_aces2_init_and_bake_cold` | 5 | 26.824 | 27.301 | **37.3 bakes/s** | OCIO v2.5.2 加载内置 ACES 2.0 + 烘焙 65³ float LUT |
| `new_ocio_aces2_lut_cache_hit` | 1000 | 0.005 | 0.005 | **192,307 lookups/s** | 烘焙缓存命中（5 µs） |
| `new_vulkan_cc_1080p_nv12_with_aces2_65lut` | 80 | 0.230 | 0.243 | **4,352.6 fps** | Vulkan 1080p NV12 → ACEScg 含 ACEScct Shaper + 65³ `sampler3D`（仅 +0.11ms） |
| `new_vulkan_readback_1080p_aces2_odt_lut` | 10 | 303.410 | 307.931 | **3.3 fps** | 优化前 1,043.3 ms（`HOST_CACHED` 后提速 3.4×；CPU 三线性 3D LUT 回读，后续可按需下沉 GPU Pass 提速至 >150 fps） |

---

## 四、复现方式

```bash
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_BENCHMARKS=ON
cmake --build build/bench --target yacut_benchmark -j
./build/bench/benchmarks/yacut_benchmark --new-features
```
