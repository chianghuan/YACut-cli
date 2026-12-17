# YACut.CLI v1 官方性能基线报告（2026-12-17 · macOS M1 Max Metal）

## 一、基线元信息

| 字段 | 值 |
| --- | --- |
| **日期 / 时间 (UTC)** | `2026-12-17T03:28:25Z` |
| **Git Commit** | `25a5ada` |
| **Profile** | `macos-arm64-m1max-metal` |
| **OS / 架构** | macOS `arm64` |
| **CPU / 内存** | Apple M1 Max / 64 GB |
| **GPU** | Apple M1 Max |
| **编译器 / 构建** | AppleClang 21.0.0 (`Release`) |
| **启用后端** | `metal+videotoolbox+audiotoolbox` |
| **OpenColorIO** | `OFF` |
| **原始快照** | [`../history/2026-12-17_v1-baseline_macos-arm64-m1max-metal.json`](../history/2026-12-17_v1-baseline_macos-arm64-m1max-metal.json) |

### 整进程内存水位总览

| 指标 | 数值 | 说明 |
| --- | ---: | --- |
| **Process Peak RSS** | **125.7 MB** | 整进程历史峰值物理常驻内存 |
| **End PSS / Footprint** | 92.9 MB | 结束态真实物理足迹（macOS `phys_footprint` / Linux `Pss` / Win `PrivateUsage`） |
| **End RSS** | 117.2 MB | 结束态物理常驻内存 |
| **End VSS** | 477519.6 MB | 结束态虚拟地址空间 |
| **End GPU Alloc** | 0.7 MB | 结束态 GPU 分配量（验证纹理/缓冲池无泄漏） |

## 二、耗时与吞吐量基线（强判定指标）

| 分类 | Benchmark | Iters | Median (ms) | Mean (ms) | P95 (ms) | Min (ms) | 吞吐量 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| core | `color_math_gamut_matrix_100k` | 15 | **0.093** | 0.093 | 0.097 | 0.093 | 1,075,268,817.2 mats/s |
| core | `editor_create_and_load_sdr` | 50 | **0.279** | 0.286 | 0.336 | 0.236 | 3,583.4 loads/s |
| core | `probe_media_mp4` | 25 | **6.739** | 6.727 | 6.857 | 6.526 | 148.4 probes/s |
| core | `probe_media_png` | 30 | **0.182** | 0.189 | 0.203 | 0.181 | 5,480.7 probes/s |
| gpu | `metal_cc_1080p_nv12_to_rgba16f` | 80 | **0.303** | 0.314 | 0.348 | 0.264 | 3,304.7 fps |
| gpu | `metal_cc_1080p_nv12_with_aces2_65lut` | 80 | **0.275** | 0.274 | 0.314 | 0.171 | 3,638.6 fps |
| gpu | `metal_cc_1080p_yuv420p_to_rgba16f` | 80 | **0.273** | 0.270 | 0.305 | 0.170 | 3,658.5 fps |
| gpu | `metal_cc_1080p_yuva420p_to_rgba16f` | 80 | **0.285** | 0.286 | 0.328 | 0.226 | 3,508.8 fps |
| gpu | `metal_readback_1080p_aces2_odt_lut` | 20 | **0.504** | 0.505 | 0.526 | 0.489 | 1,982.1 fps |
| gpu | `metal_readback_1080p_rgba16f_to_bgra8` | 20 | **0.593** | 0.599 | 0.663 | 0.556 | 1,685.2 fps |
| gpu | `metal_readback_1080p_rgba16f_to_nv12` | 20 | **0.402** | 0.410 | 0.479 | 0.384 | 2,485.9 fps |
| lottie | `lottie_render_1080p` | 40 | **1.103** | 1.276 | 1.916 | 1.079 | 906.9 fps |
| lottie | `lottie_render_640x360` | 60 | **0.194** | 0.194 | 0.202 | 0.168 | 5,165.2 fps |
| playback | `e2e_play_multilayer_720p_2s_gpu` | 2 | **2024.787** | 2024.787 | 2025.213 | 2024.360 | 29.6 fps |
| playback | `e2e_play_seek_720p_gpu` | 12 | **11.957** | 13.511 | 29.360 | 4.660 | 83.6 seeks/s |
| playback | `e2e_play_ttff_720p_gpu` | 5 | **32.669** | 34.510 | 44.610 | 30.802 | 30.6 starts/s |
| scrub | `e2e_scrub_coalesce_burst_720p_gpu` | 5 | **306.773** | 307.110 | 308.045 | 306.430 | 195.6 events/s |
| scrub | `e2e_scrub_exact_seek_720p_gpu` | 3 | **149.308** | 153.463 | 163.957 | 147.123 | 53.6 steps/s |
| scrub | `e2e_scrub_keyframe_sweep_720p_gpu` | 4 | **34.678** | 35.270 | 37.816 | 33.907 | 346.0 steps/s |
| grab | `e2e_grab_30frames_720p_gpu` | 5 | **65.197** | 65.178 | 67.006 | 63.609 | 460.1 fps |
| export | `e2e_export_720p_3s_mp4_gpu` | 3 | **461.704** | 467.070 | 480.625 | 458.880 | 194.9 fps |
| export | `e2e_export_alpha_720p_1s_gpu` | 3 | **124.061** | 123.749 | 124.706 | 122.480 | 241.8 fps |
| export | `e2e_export_multilayer_720p_3s_mp4_gpu` | 3 | **491.932** | 491.735 | 494.379 | 488.895 | 182.9 fps |

## 三、分项内存水位基线（VSS / RSS / PSS-Footprint / GPU）

| Benchmark | PSS Peak (MB) | PSS After (MB) | PSS Delta (MB) | RSS Peak (MB) | VSS Peak (MB) | GPU Peak (MB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `color_math_gamut_matrix_100k` | **12.6** | 12.6 | +0.0 | 25.7 | 477412.9 | 0.1 |
| `editor_create_and_load_sdr` | **12.6** | 12.6 | +0.2 | 25.7 | 477412.9 | 0.1 |
| `probe_media_mp4` | **12.3** | 12.3 | +8.5 | 25.1 | 477412.9 | 0.1 |
| `probe_media_png` | **12.3** | 12.3 | +0.0 | 25.1 | 477412.9 | 0.1 |
| `metal_cc_1080p_nv12_to_rgba16f` | **66.6** | 66.6 | +46.7 | 35.3 | 477428.5 | 36.2 |
| `metal_cc_1080p_nv12_with_aces2_65lut` | **112.7** | 112.7 | +24.4 | 65.4 | 477458.3 | 67.6 |
| `metal_cc_1080p_yuv420p_to_rgba16f` | **130.4** | 130.4 | +0.0 | 83.0 | 477476.0 | 77.3 |
| `metal_cc_1080p_yuva420p_to_rgba16f` | **136.2** | 136.2 | +0.0 | 88.8 | 477481.7 | 83.1 |
| `metal_readback_1080p_aces2_odt_lut` | **126.8** | 126.8 | +6.1 | 79.5 | 477472.4 | 73.7 |
| `metal_readback_1080p_rgba16f_to_bgra8` | **84.2** | 84.2 | +5.9 | 52.9 | 477445.7 | 45.4 |
| `metal_readback_1080p_rgba16f_to_nv12` | **70.3** | 70.3 | +3.6 | 39.0 | 477431.8 | 39.5 |
| `lottie_render_1080p` | **40.5** | 40.5 | +0.1 | 55.0 | 477446.3 | 0.7 |
| `lottie_render_640x360` | **65.5** | 40.4 | -25.1 | 68.0 | 477460.0 | 0.7 |
| `e2e_play_multilayer_720p_2s_gpu` | **117.3** | 117.3 | +45.3 | 67.8 | 477493.7 | 94.9 |
| `e2e_play_seek_720p_gpu` | **74.8** | 74.7 | +30.9 | 61.6 | 477486.2 | 57.0 |
| `e2e_play_ttff_720p_gpu` | **63.6** | 55.3 | +14.8 | 60.5 | 477473.6 | 0.7 |
| `e2e_scrub_coalesce_burst_720p_gpu` | **84.6** | 84.6 | +36.4 | 69.3 | 477641.5 | 386.4 |
| `e2e_scrub_exact_seek_720p_gpu` | **78.6** | 78.6 | +30.1 | 68.5 | 477547.8 | 144.6 |
| `e2e_scrub_keyframe_sweep_720p_gpu` | **88.5** | 88.5 | +41.0 | 73.0 | 477484.7 | 47.7 |
| `e2e_grab_30frames_720p_gpu` | **88.3** | 88.2 | +38.3 | 73.0 | 477491.9 | 72.5 |
| `e2e_export_720p_3s_mp4_gpu` | **67.5** | 67.5 | +9.9 | 91.1 | 477491.3 | 0.7 |
| `e2e_export_alpha_720p_1s_gpu` | **92.9** | 92.9 | +24.2 | 117.2 | 477519.6 | 0.7 |
| `e2e_export_multilayer_720p_3s_mp4_gpu` | **70.6** | 68.7 | +1.2 | 92.9 | 477494.3 | 0.7 |

## 四、播放与 Scrub 呈现遥测（信息性参考指标，非跨机强红线）

| Benchmark | Presented / Expected | Dropped | Janks (>1.5×) | Severe Janks (>3.0×) | Max Gap (ms) | Pres FPS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `e2e_play_multilayer_720p_2s_gpu` | 61 / 60 | 0 | 0 | 0 | 40.01 | 30.4 |
| `e2e_scrub_coalesce_burst_720p_gpu` | 51 / 60 | 0 | 0 | 0 | 53.26 | 166.2 |
| `e2e_scrub_keyframe_sweep_720p_gpu` | 13 / 12 | 0 | 0 | 0 | 4.69 | 374.4 |

> 注：`e2e_scrub_coalesce_burst_720p_gpu` 的 `Expected=60` 代表高频拖动事件输入总数，引擎按设计合并冗余中间落点，因此 `Presented < 60` 且 `Dropped = 0` 属预期行为。

## 五、复现与后续回归对比命令

```bash
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_BENCHMARKS=ON
cmake --build build/bench --target yacut_benchmark -j

./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal \
  > benchmarks/history/$(date +%Y-%m-%d)_$(git rev-parse --short HEAD)_macos-arm64-m1max-metal.json

python3 benchmarks/scripts/compare_bench.py \
  benchmarks/baselines/macos-arm64-m1max-metal.json \
  benchmarks/history/$(date +%Y-%m-%d)_$(git rev-parse --short HEAD)_macos-arm64-m1max-metal.json
```
