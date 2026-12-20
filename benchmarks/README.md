# YACut.CLI 性能基准与回归追踪体系（`benchmarks/`）

本目录长期维护 YACut.CLI 的性能基准代码、生效基线、历史版本快照、阶段报告与自动化回归对比工具。

---

## 一、目录结构与维护约定

```text
benchmarks/
├── README.md                    # 本说明文档
├── CMakeLists.txt               # 基准可执行程序构建入口
├── src/                         # 模块化基准测试源码
│   ├── bench_harness.{hpp,cpp}  # 计时器、warmup、统计、表格/CSV/JSON 输出
│   ├── bench_memory.{hpp,cpp}   # 跨平台内存水位采集（VSS / RSS / PSS-Footprint / Peak RSS）
│   ├── bench_memory_apple.mm    # macOS Metal GPU 分配量与 GPU 型号采集
│   ├── bench_core.cpp           # probe_media / editor_load / color_math / effect_direct & lua_uniform_eval / OCIO
│   ├── bench_gpu.cpp            # Metal / Vulkan 1080p 色转、Readback、65³ 3D LUT、单 Pass & 5-Pass Multi-Pass 自定义 Shader（burn_wipe / glow_burn_wipe）
│   ├── bench_lottie.cpp         # ThorVG Lottie 640×360 / 1080p 矢量渲染
│   ├── bench_playback_scrub.cpp # Headless GPU 直通播放（TTFF / Seek / 多轨实时播放）与 Scrub（快拖 / 精拖 / 高频合并）
│   ├── bench_e2e.cpp            # 端到端抽帧（Grabber）与导出（单轨 MP4 / 多轨 MP4 / 透明 Alpha）
│   └── main.cpp                 # CLI 入口
├── baselines/                   # 当前“官方生效基线”（按硬件 Profile 分文件；仅显式切换基线时更新）
├── history/                     # 历史版本快照（只增不改，永不覆盖历史记录）
├── reports/                     # 人类可读报告与版本演进总表（INDEX.md）
└── scripts/
    ├── compare_bench.py         # 零依赖 Python 3 对比脚本（耗时 + 内存红线 + 播放/Scrub 遥测）
    └── generate_report.py       # 零依赖 Python 3 报告生成脚本（由 JSON 快照自动生成标准 Markdown 报告）
```

### 版本更新铁律
1. **历史只追加、不覆盖**：每次发版或重要优化，将新运行产出的 JSON 存入 `history/<YYYY-MM-DD>_<version_or_sha>_<profile>.json`，并在 [reports/INDEX.md](reports/INDEX.md) 末尾追加一行。
2. **基线显式切换**：日常回归永远锚定 `baselines/<profile>.json`，防止每版微劣化累积成严重退化；只有明确决定切换官方基线时，才更新 `baselines/<profile>.json`（旧基线在 `history/` 中永久保留）。
3. **同 Profile 对比**：不同机器/OS/后端（如 `macos-arm64-m1max-metal` vs `win-x64-rtx3060ti-vulkan`）各自维护独立基线文件，不做跨机强红线对比。

---

## 二、构建与运行方式

```bash
# 1. Release 模式配置并构建基准程序
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_BENCHMARKS=ON
cmake --build build/bench --target yacut_benchmark -j

# 2. 终端人类可读汇总（含耗时、吞吐、VSS/RSS/PSS/GPU 内存水位及播放/Scrub 遥测）
./build/bench/benchmarks/yacut_benchmark --profile=macos-arm64-m1max-metal

# 3. 导出机器可读 JSON 快照到 history/
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal \
  > benchmarks/history/$(date +%Y-%m-%d)_$(git rev-parse --short HEAD)_macos-arm64-m1max-metal.json

# 4. 与当前官方基线自动比对（返回码：0=PASS/WARN，1=FAIL）
python3 benchmarks/scripts/compare_bench.py \
  benchmarks/baselines/macos-arm64-m1max-metal.json \
  benchmarks/history/<new_snapshot>.json

# 5. 从 JSON 快照一键生成标准 Markdown 报告
python3 benchmarks/scripts/generate_report.py \
  benchmarks/history/<new_snapshot>.json \
  --output benchmarks/reports/$(date +%Y-%m-%d)_<tag>_macos-arm64-m1max-metal.md

# 6. 常用过滤参数
./build/bench/benchmarks/yacut_benchmark --list                  # 列出所有基准项
./build/bench/benchmarks/yacut_benchmark --filter=effect_        # 仅运行 .yafx 直通 / Lua 5.4 参数求值微基准
./build/bench/benchmarks/yacut_benchmark --filter=custom_shader  # 仅运行单 Pass / Multi-Pass 1080p 自定义 Shader GPU 基准
./build/bench/benchmarks/yacut_benchmark --filter=scrub          # 仅运行 Scrub 相关基准
./build/bench/benchmarks/yacut_benchmark --filter=export         # 仅运行导出相关基准
./build/bench/benchmarks/yacut_benchmark --cpu-only              # 强制禁用 GPU/硬编解测纯 CPU 兜底
```

---

## 三、指标体系与非劣化判定标准

### 1. 耗时与吞吐（强判定指标）
| 类别 | `WARN` 门槛 | `FAIL` 门槛 | 设计理由 |
| --- | --- | --- | --- |
| **端到端路径**（`e2e_*`：播放 / Scrub / 抽帧 / 导出） | `>+5%` 且 `>+0.5 ms` | `>+10%` 且 `>+1.0 ms` | 直接影响用户体感，门槛最严 |
| **毫秒级算子 / Readback**（基线 `≥ 1.0 ms`） | `>+8%` 且 `>+0.10 ms` | `>+15%` 且 `>+0.20 ms` | 过滤系统调度抖动同时拦住显著退化 |
| **亚毫秒微基准 / 单 Pass GPU**（基线 `< 1.0 ms`） | `median >+15% & >+0.05 ms`（或 `min >+15% & >+0.03 ms`） | `median >+30% & >+0.10 ms`（或 `min >+30% & >+0.08 ms`） | 相对+绝对双门槛，避免 GPU 动态变频噪声误报，同时稳定拦截编译折叠退化 |

### 2. 内存水位（强判定指标，按 OS 标准拆分）
- **VSS**（Virtual Set Size）：进程虚拟地址空间（macOS `virtual_size` / Linux `VmSize` / Windows Virtual Memory）
- **RSS**（Resident Set Size）：物理常驻内存（macOS `resident_size` / Linux `VmRSS` / Windows `WorkingSetSize`）
- **PSS / Footprint**：真实独占+按比例分摊物理内存（macOS `phys_footprint` / Linux `smaps_rollup Pss` / Windows `PrivateUsage`；不含共享系统库重复计数，释放后真实回落）
- **Peak RSS**：整进程运行期间最高物理内存水位
- **GPU Alloc**：macOS Metal `device.currentAllocatedSize`（其余平台记录 `null`）
- **内存红线**：单项 `pss_peak_mb` 增幅 `>+15%` 且 `>+20 MB` 标 `WARN`，`>+30%` 且 `>+50 MB` 标 `FAIL`。

### 3. 播放与 Scrub 呈现遥测（信息性参考指标，不作跨机强红线）
- `presented_frames` / `expected_frames`（实际与期望上屏帧数）
- `dropped_frames`（掉帧 / 缺失帧数）
- `jank_count`（卡顿次数：相邻上屏帧间隔 `> 1.5 × 目标帧周期`）
- `severe_jank_count`（严重卡顿次数：相邻帧间隔 `> 3.0 × 目标帧周期`）
- `max_frame_gap_ms`（最大单次帧间间隔）与 `presented_fps`（实测上屏帧率）
- 该组指标因宿主机瞬时负载、调度器和节能策略差异可能存在波动，**默认全部落盘并展示在对比报告第 3 节，但不触发 CI FAIL**。
