# YACut.CLI v1 性能基线报告（Vulkan / Metal 回归核验与优化总结）

> **报告日期**：2026-12-17  
> **对照历史基线**：`f66d57b`（Lottie / Alpha 透明视频导出 / ACES 2.0 + OpenColorIO v2 3D LUT 合并前）  
> **确立官方 v1 基线**：
> - macOS M1 Max（Metal + VideoToolbox + AudioToolbox）：[`baselines/macos-arm64-m1max-metal.json`](../baselines/macos-arm64-m1max-metal.json)
> - Windows RTX 3060 Ti（Vulkan + D3D11VA + OCIO 2.5.2）：[`baselines/win-x64-rtx3060ti-vulkan.json`](../baselines/win-x64-rtx3060ti-vulkan.json)

---

## 一、核心结论与关键优化落地

1. **近期大特性（ThorVG Lottie、Alpha 透明视频导出、ACES 2.0 / OCIO 3D LUT）在双端主链路零劣化**。
2. **Vulkan 回读巨坑彻底修复（Windows RTX 3060 Ti，最高提速 285×）**：
   - 回读缓冲升级为优先分配 `HOST_VISIBLE | HOST_COHERENT | HOST_CACHED`（回落 `HOST_CACHED` + `vkInvalidateMappedMemoryRanges`），避免独显 Write-Combining 显存逐像素读取停顿；
   - 为线性 `RGBA16F → SDR` 路径引入 **65,536 项精确 IEEE 754 binary16 OETF 查找表**。
   - **收益**：1080p `RGBA16F → BGRA8` `884.9 ms → 3.10 ms`（**285.4×**）；`RGBA16F → NV12` `826.9 ms → 5.90 ms`（**140.2×**）；720p 30 帧抽帧 `13,197 ms → 311.1 ms`（**42.4×**）；720p 3s MP4 导出 `34,066 ms → 997.4 ms`（**34.2×**）。
3. **macOS Apple Silicon 优化与功能补齐（AppleClang + Metal）**：
   - **`color_math::gamut_matrix` 编译期常量表**：修复 AppleClang 21 加入 Bradford CAT 后丢失内联折叠的问题（`2.961 ms → 0.093 ms`，**31.8× 恢复至与基线一致**），同时让动态运行期调用也降为 O(1) 查表。
   - **Metal `readback()` 缓冲复用 + GPU 硬件 3D ODT LUT**：取消每帧 `newBufferWithLength:` 临时分配并接入 `texture3d` ODT LUT 采样，1080p NV12 回读提速至 **0.401 ms（2,493 fps）**、BGRA8 回读提速至 **0.618 ms（1,618 fps）**、65³ ACEScct ODT LUT 回读仅 **0.506 ms（1,974 fps）**，720p 30 帧抽帧从 `78.4 ms` 压至 **63.8 ms（470 fps，反超历史基线 `f66d57b` 15%）**。

---

## 二、macOS M1 Max（Metal + VideoToolbox）v1 官方基线全量数据

> **测试环境**：Apple M1 Max（10 核 CPU / 64 GB 统一内存），macOS 27.2.1 (`arm64`)，AppleClang 21.0.0，`-O3 -DNDEBUG` Release，OCIO: OFF（65³ LUT 采用等价 ACEScct 合成表压测 Metal `texture3d`）。

### 1. 耗时、吞吐与内存水位（VSS / RSS / PSS-Footprint / GPU Alloc）

| Benchmark | 类别 | Iters | Median (ms) | P95 (ms) | Min (ms) | 吞吐量 | PSS Peak (MB) | RSS Peak (MB) | VSS Peak (MB) | GPU Peak (MB) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `probe_media_mp4` | core | 25 | 7.179 | 7.428 | 6.892 | 139.3 probes/s | 12.4 | 25.1 | 477417.4 | 0.1 |
| `probe_media_png` | core | 30 | 0.192 | 0.276 | 0.181 | 5,208.3 probes/s | 12.4 | 25.2 | 477417.4 | 0.1 |
| `editor_create_and_load_sdr` | core | 50 | 0.270 | 0.324 | 0.223 | 3,702.6 loads/s | 12.6 | 25.7 | 477417.4 | 0.1 |
| `color_math_gamut_matrix_100k` | core | 15 | 0.099 | 0.116 | 0.093 | 1.01G mats/s | 12.6 | 25.7 | 477417.4 | 0.1 |
| `metal_cc_1080p_nv12_to_rgba16f` | gpu | 80 | 0.311 | 0.357 | 0.184 | **3,211.1 fps** | 62.1 | 35.2 | 477437.0 | 36.2 |
| `metal_readback_1080p_rgba16f_to_nv12` | gpu | 20 | **0.401** | 0.494 | 0.371 | **2,493.1 fps** | 65.9 | 39.0 | 477440.4 | 39.5 |
| `metal_readback_1080p_rgba16f_to_bgra8` | gpu | 20 | **0.618** | 0.699 | 0.593 | **1,617.7 fps** | 79.7 | 52.8 | 477454.2 | 45.4 |
| `metal_cc_1080p_nv12_with_aces2_65lut` | gpu | 80 | **0.275** | 0.336 | 0.174 | **3,637.5 fps** | 108.3 | 65.4 | 477466.8 | 67.6 |
| `metal_readback_1080p_aces2_odt_lut` | gpu | 20 | **0.506** | 0.552 | 0.487 | **1,974.4 fps** | 122.4 | 79.5 | 477481.0 | 73.7 |
| `metal_cc_1080p_yuv420p_to_rgba16f` | gpu | 80 | 0.275 | 0.345 | 0.193 | **3,641.9 fps** | 130.4 | 83.0 | 477484.5 | 77.3 |
| `metal_cc_1080p_yuva420p_to_rgba16f` | gpu | 80 | 0.276 | 0.320 | 0.175 | **3,629.2 fps** | 136.2 | 88.8 | 477490.3 | 83.1 |
| `lottie_render_640x360` | lottie | 60 | 0.193 | 0.208 | 0.165 | **5,175.7 fps** | 51.8 | 55.3 | 477455.7 | 0.7 |
| `lottie_render_1080p` | lottie | 40 | 1.092 | 1.112 | 1.069 | **915.4 fps** | 40.5 | 55.0 | 477450.9 | 0.7 |
| `e2e_play_ttff_720p_gpu` | playback | 5 | **31.946** | 33.943 | 29.961 | 31.3 starts/s | 58.2 | 60.3 | 477481.1 | 0.7 |
| `e2e_play_seek_720p_gpu` | playback | 12 | **12.759** | 32.336 | 4.614 | 78.4 seeks/s | 74.2 | 61.1 | 477489.0 | 58.3 |
| `e2e_play_multilayer_720p_2s_gpu` | playback | 2 | 2,023.7 | 2,025.9 | 2,021.5 | 29.6 fps | 108.2 | 66.0 | 477495.9 | 94.3 |
| `e2e_scrub_keyframe_sweep_720p_gpu` | scrub | 4 | **35.587** | 36.525 | 35.091 | **337.2 steps/s** (~3.0 ms/步) | 85.0 | 69.7 | 477485.2 | 39.7 |
| `e2e_scrub_exact_seek_720p_gpu` | scrub | 3 | **150.622** | 154.748 | 149.840 | 53.1 steps/s (~18.8 ms/步) | 75.1 | 65.2 | 477548.4 | 140.7 |
| `e2e_scrub_coalesce_burst_720p_gpu` | scrub | 5 | 307.687 | 309.546 | 305.910 | 195.0 events/s | 81.3 | 66.1 | 477645.3 | **399.6*** |
| `e2e_grab_30frames_720p_gpu` | grab | 5 | **63.824** | 65.561 | 61.981 | **470.0 fps** | 85.0 | 69.8 | 477493.0 | 72.5 |
| `e2e_export_720p_3s_mp4_gpu` | export | 3 | **463.452** | 467.009 | 462.104 | **194.2 fps** (6.5× 实时) | 64.7 | 88.4 | 477504.3 | 0.7 |
| `e2e_export_multilayer_720p_3s_mp4_gpu` | export | 3 | **490.300** | 506.538 | 488.742 | **183.6 fps** (6.1× 实时) | 71.2 | 94.2 | 477508.6 | 0.7 |
| `e2e_export_alpha_720p_1s_gpu` (ProRes 4444) | export | 3 | **122.102** | 122.892 | 120.733 | **245.7 fps** (8.2× 实时) | 96.7 | 119.6 | 477523.0 | 0.7 |

> - **整进程内存水位**：Peak RSS = **131.6 MB**，结束态 PSS/Footprint = **96.7 MB**，结束态 GPU Alloc = **0.7 MB**（确认无显存/纹理池泄漏）。
> - \* `e2e_scrub_coalesce_burst_720p_gpu` 瞬时 GPU 分配峰值达 **399.6 MB**（高频突发拖动期间 `CVMetalTextureCache` 尚未刷新释放 IOSurface 缓存），用例结束后自动回落至 `0.7 MB`，后续可作为 Scrub 瞬时显存优化观察点。

### 2. 播放与 Scrub 呈现遥测（信息性参考指标）

| Benchmark | Presented / Expected | Dropped | Janks (>1.5×) | Severe (>3×) | Max Gap (ms) | Pres FPS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `e2e_play_multilayer_720p_2s_gpu` | 61 / 60 | **0** | **0** | **0** | 39.53 | 30.4 |
| `e2e_scrub_keyframe_sweep_720p_gpu` | 13 / 12 | **0** | **0** | **0** | 4.54 | 355.9 |
| `e2e_scrub_coalesce_burst_720p_gpu` | 51 / 60 *(高频合并)* | 0 | 0 | 0 | 51.01 | 167.7 |

---

## 三、Windows RTX 3060 Ti（Vulkan + OCIO 2.5.2）A/B 回归与优化对照

> **测试环境**：Windows 11（MSYS2 UCRT64 GCC 16.2.0，`-O3 -DNDEBUG` Release），NVIDIA GeForce RTX 3060 Ti（Vulkan 1.4.357），OpenColorIO 2.5.2。

| Benchmark | 基线 `f66d57b`<br>Median (ms) | 特性合入 `91608e7`<br>Median (ms) | `91608e7` vs 基线 | 本分支优化后<br>Median (ms) | 优化后吞吐量 | 优化后 vs 基线 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `probe_media_mp4` | 6.740 | 6.629 | -1.6%（持平） | 6.638 | 150.7 probes/s | -1.5% |
| `probe_media_png` | 0.417 | 0.379 | -9.1%（持平） | 0.387 | 2,585.6 probes/s | -7.2% |
| `editor_create_and_load_sdr` | 1.394 | 1.435 | +2.9%（+0.04 ms） | 1.431 | 698.7 loads/s | +2.7% |
| `color_math_gamut_matrix_100k` | 0.063 | 0.063 | 0.0%（持平） | 0.063 | 1.59G mats/s | 0.0% |
| `vulkan_cc_1080p_nv12_to_rgba16f` | 0.114 | 0.120 | +5.3%（+6 µs） | 0.118 | **8,496.2 fps** | +3.5% |
| `vulkan_cc_1080p_yuv420p_to_rgba16f` | 0.483 | 0.485* | +0.4%（持平） | 0.122 | **8,227.1 fps** | -74.7%（GPU 满频） |
| `vulkan_cc_1080p_yuva420p_to_rgba16f` | 0.627 | 0.628* | +0.2%（持平） | 0.123 | **8,097.2 fps** | -80.4%（GPU 满频） |
| `vulkan_readback_1080p_rgba16f_to_nv12` | 826.898 | 834.618 | +0.9%（持平） | **5.897** | **169.6 fps** | **140.2× 加速** |
| `vulkan_readback_1080p_rgba16f_to_bgra8` | 884.931 | 889.675 | +0.5%（持平） | **3.101** | **322.5 fps** | **285.4× 加速** |
| `e2e_grab_30frames_720p_gpu` | 13,197.0 | 13,230.7 | +0.3%（持平） | **311.1** | **96.4 fps** | **42.4× 加速** |
| `e2e_export_720p_3s_mp4_gpu`（90 帧） | 34,066.3 | 34,440.7 | +1.1%（持平） | **997.4** | **90.2 fps** | **34.2× 加速** |
| `lottie_render_640x360` | — | — | — | 0.264 | **3,786.4 fps** | 新特性基线 |
| `lottie_render_1080p` | — | — | — | 1.359 | **735.7 fps** | 新特性基线 |
| `ocio_aces2_init_and_bake_cold` | — | — | — | 26.824 | 37.3 bakes/s | 新特性基线 |
| `ocio_aces2_lut_cache_hit` | — | — | — | 0.005 | 192,307 lookups/s | 新特性基线 |
| `vulkan_cc_1080p_nv12_with_aces2_65lut` | — | — | — | 0.230 | **4,352.6 fps** | 仅 +0.11 ms |
| `vulkan_readback_1080p_aces2_odt_lut` | — | — | — | 303.410 | 3.3 fps | `HOST_CACHED` 后提速 3.4×（CPU 三线性回读，后续可下沉 GPU Compute） |

> 后续在 Windows 上使用新版 `yacut_benchmark --json --profile=win-x64-rtx3060ti-vulkan` 复跑一次，即可自动补全 Windows 端的 VSS/RSS/PSS 内存水位与播放/Scrub 遥测数据。
