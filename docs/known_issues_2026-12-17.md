# YACut.CLI 已知问题与工程缺口审计（2026-12-17）

> **审计日期**：2026-12-17
> **最后更新**：2026-12-19
> **审计基线**：`master`（本文件最后更新时 `b17b8f4`；桌面端 macOS arm64 / Windows x64 全量单测与引擎压测均通过，无活跃 P0 崩溃/UAF/死锁缺陷）
> **说明**：本文档记录**当前仍未解决的性能瓶颈、潜伏架构隐患、能力缺口与实机验证缺口**，并保留本轮已收口项的验收结论用于追溯；状态以总览表为准。

---

## 总览表

| 编号 | 优先级 | 类别 | 模块 | 问题简述 |
| :--- | :---: | :--- | :--- | :--- |
| `KI-01` | ✅ 已解决 | 性能瓶颈 | `platform/vulkan` | Vulkan 回读已下沉至 Compute Shader（`readback.comp` 编译为 U8/NV12/P010 三档 + `sampler3D` 硬件三线性 LUT + `DEVICE_LOCAL` 紧凑打包），1080p ACES 2.0 65³ ODT LUT 从 303.4 ms（3.3 fps）提速至 **0.995 ms（1,004.8 fps，~305×）**（2026-12-19 收口） |
| `KI-02` | ✅ 已解决 | 性能瓶颈 | `platform/vulkan` / `ffmpeg` / `editor` | 已打通 Windows（Vulkan Compute → 共享 D3D11 NT Handle 2-plane NV12/P010 → `FFmpegHwVideoEncoder` `AV_PIX_FMT_D3D11`）与 Linux（Vulkan Compute → DMA-BUF fd → `AV_PIX_FMT_VAAPI`）GPU 纹理零拷贝直通硬编（2026-12-19 收口；Linux 待宿主机实机回归） |
| `KI-03` | ✅ 已解决 | 性能/显存 | `editor/ops` / `core/runtime` | 已落地基于画布与片段全周期 `max_abs_scale` 的静态分桶反向分辨率推导（`0.5×`/`1×`/原尺寸三桶 + 等比降采样，零跳变、零纹理池抖动，2026-12-19 收口） |
| `KI-04` | ✅ 已解决 | 生命周期隐患 | `core/runtime/render_plan` | `SequenceSpec::timeline` 已升级为 `std::shared_ptr<const Timeline>`，快变 `EffectParams` 每帧独立传入，`CachedRenderPlanBuilder` 改用 `std::weak_ptr<const SequenceSpec>`（2026-12-18 收口） |
| `KI-05` | 🟡 P1 | 跨平台验证 | `platform/linux` / `platform/windows` | Ubuntu 24.04 无头单测/压测/Sanitizers/Fuzz 已通过；仍缺物理 Linux GPU/VA-API/NVDEC/V4L2/ALSA 实机回归及 Windows 物理 HDR 显示器点亮验收 |
| `KI-06` | 🟡 P1 | 跨平台落地 | `platform/{ios,android,ohos}` | 移动端与鸿蒙后端仅为目录与 CMake 占位，尚未落地原生渲染、音频与硬编硬解 |
| `KI-07` | 🟡 P1 | NLE 核心缺口 | `editor/ops` / `draft` | `TransitionOp`、单片段 `EffectOp`（`clip.effects[]`）、Crop/旋转/锚点/透明度/镜像翻转（`flip_x`/`flip_y`）、扩展混合模式（`screen`/`overlay`/`soft_light` + L1 `blend_mode`）与泛型关键帧已落地；剩余 `MaskApplyOp` 透传占位、调节层、复合片段草稿入口与文字字幕轨 |
| `KI-08` | ✅ 已解决 | 色彩管线缺口 | `core/cube_lut` / `draft` / `editor/ops` | 素材级 `assets[id].idt` `.cube` 3D LUT（自动线性烘焙）、`assets[id].color_override` 纯元数据色彩覆盖与 GPU/CPU `ColorNormalizeOp` 全端 LUT 求值已全部收口（2026-12-19） |
| `KI-09` | 🟢 P2 | 色彩管线缺口 | `core/color_management` | 移动端跳过 OpenColorIO 走轻量后端，尚无内置相机 Log 数学曲线与精简 RRT/ODT |
| `KI-10` | 🟢 P2 | 音频缺口 | `editor/audio_pipeline` / `editor/exporter` | WSOLA 变速不变调（`preserve_pitch`）与 ITU-R BS.1770-4 LUFS 两遍响度归一化 + 4× True Peak Limiter 已落地（2026-12-19）；剩余 Audio Ducking 与混音热路径 SIMD/`vDSP` 向量化 |
| `KI-11` | 🟢 P2 | 容器边界 | `editor/export_wav` | WAV 导出仅写 32-bit RIFF 头，输出超过 4 GB 时长度字段溢出截断（未支持 RF64） |
| `KI-12` | ✅ 已解决 | 工具链与交付 | `apps/yacut_cli` / `draft` / `editor` | 已落地 Workflow/Export Preset + Preflight、Draft v1 JSON Schema 与字段级校验器、`analyze_media_audio` 单遍音频感知，以及独立无头 `yacut` CLI（`presets`/`doctor`/`--version`/`probe`/`inspect-video`/`extract-audio`/`validate`/`export`/`audio analyze` + `--json`/JSONL 协议，2026-12-19 收口） |
| `KI-13` | 🟢 P2 | 高阶工程能力 | `editor` / `pipeline` | 缺少增量编辑命令与 Undo/Redo、代理剪辑（Proxy Media）自动切换与导出断点续导 |

---

## 问题明细

### `KI-01`（✅ 已解决，2026-12-19 收口）：Vulkan ODT 3D LUT 与 NV12/P010/BGRA8 回读已下沉至 GPU Compute

- **涉及文件**：[`src/yacut/platform/vulkan/vulkan_readback.cpp`](../src/yacut/platform/vulkan/vulkan_readback.cpp)、[`src/yacut/platform/vulkan/shaders/readback.comp`](../src/yacut/platform/vulkan/shaders/readback.comp)
- **收口结果**：
  - 在 Vulkan 侧落地 3 个纯 Vulkan 1.1 Core Compute Shader（零 8/16-bit storage 扩展依赖，4×2 块打包 NV12、2×2 块打包 P010），在 GPU 侧使用硬件 `sampler3D` 执行 ACES 2.0 65³ ODT / `.cube` 3D LUT、ACEScct Log Shaper、Bradford 色域矩阵、PQ/HLG/BT.2390/sRGB/BT.709 OETF、TPDF 抖动与紧凑目标格式打包，再经 `vkCmdCopyBuffer` 回读紧凑字节流（同格式 8-bit 直通保持 `vkCmdCopyImageToBuffer`）；
  - Windows x64 Release 实测（`yacut_benchmark --filter=readback`）：1080p `vulkan_readback_1080p_aces2_odt_lut` 从 **303.4 ms（3.3 fps）** 降至 **0.995 ms（1,004.8 fps，提速 ~305×）**；`rgba16f_to_nv12` **0.406 ms（2,462.4 fps）**；`rgba16f_to_bgra8` **0.879 ms（1,137.5 fps）**。

---

### `KI-02`（✅ 已解决，2026-12-19 收口）：Windows / Linux GPU 纹理零拷贝直通硬编已打通

- **涉及文件**：[`src/yacut/platform/vulkan/vulkan_readback.cpp`](../src/yacut/platform/vulkan/vulkan_readback.cpp)、[`src/yacut/platform/windows/windows_backends.cpp`](../src/yacut/platform/windows/windows_backends.cpp)、[`src/yacut/ffmpeg/hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp)
- **收口结果**：
  - `VulkanGpuContext::export_platform_buffer()` 复用 `readback.comp` Compute Pass 在 `DEVICE_LOCAL` 显存内生成紧凑 NV12/P010，经 `vkCmdCopyBufferToImage` 直接写入 2-plane 外部共享显存（Windows 由 `make_d3d11_export_surface_allocator()` 分配共享 `ID3D11Texture2D` NT Handle 并导入 Vulkan；Linux 导出 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT` 线性 DMA-BUF fd），零 PCIe 回读、零 CPU 拷贝；
  - `FFmpegHwVideoEncoder` 实现 `accepts_platform_buffer()`：Windows 下以 `AV_PIX_FMT_D3D11` 打开 NVENC/QSV/AMF，经 `OpenSharedResource1` + GPU 显存内 `CopySubresourceRegion` 直送编码器（驱动不支持时自动降级常规路径）；Linux 下经 `AV_PIX_FMT_DRM_PRIME` → `av_hwframe_map(AV_PIX_FMT_VAAPI)` 零拷贝直送 VA-API（Linux 宿主机实机回归归入 `KI-05`）。

---

### `KI-03`（✅ 已解决，2026-12-19 收口）：已落地基于画布与片段全周期最大缩放的反向分辨率推导

- **涉及文件**：[`src/yacut/core/runtime/effect_params.hpp`](../src/yacut/core/runtime/effect_params.hpp)、[`src/yacut/core/runtime/render_plan.hpp`](../src/yacut/core/runtime/render_plan.hpp)、[`src/yacut/core/runtime/render_plan.cpp`](../src/yacut/core/runtime/render_plan.cpp)、[`src/yacut/editor/ops/color_normalize_op.cpp`](../src/yacut/editor/ops/color_normalize_op.cpp)
- **收口结果**：
  - `EffectParams::max_abs_scale()` 按片段全生命周期关键帧曲线求得最大缩放静态上界，`RenderPlan` 构建期按三档静态分桶（`<=0.5×` 落半画布桶、`<=1.0×` 落 1× 画布桶、`>1.0×` 保持原尺寸桶 `0×0`）写入 `ColorNormalizeOp::max_output_width/height`，杜绝关键帧缩放动画切桶跳变与纹理池抖动；
  - `eval_color_normalize()` 在 GPU 与 CPU 路径均按严格等比缩放至上限，保持源宽高比不变，下游 `CompositorOp` 与 `query_clip_bounds` / `hit_test` 几何像素级零感知。

---

### `KI-04`（✅ 已解决，2026-12-18 收口）：`SequenceSpec` 生命周期已改为不可变共享快照

- **涉及文件**：[`src/yacut/core/runtime/render_plan.hpp`](../src/yacut/core/runtime/render_plan.hpp#L196-L211)、[`src/yacut/core/runtime/render_plan.hpp`](../src/yacut/core/runtime/render_plan.hpp#L229-L262)
- **收口结果**：
  - `SequenceSpec::timeline` 已升级为 `std::shared_ptr<const Timeline>`，整个 `SequenceSpec` 通过 `SequenceSpecSnapshot` 跨线程共享；
  - 快变 `EffectParams` 不再保存在 `SequenceSpec` 内，改为每帧随 `EffectParamsVersion::acquire()` 快照独立传入；
  - `CachedRenderPlanBuilder` 已改用 `std::weak_ptr<const SequenceSpec>` 识别同代快照，避免裸指针悬空与 ABA 地址复用。
- **剩余工作**：复合片段（`compound_clips`）的草稿入口与跨帧缓存仍属于 `KI-13` 的产品化范围，不再是生命周期阻塞项。

---

### `KI-05`（🟡 P1）：Linux 物理硬件与 Windows 物理 HDR 显示器待实机回归验收

- **涉及文件**：[`src/yacut/ffmpeg/linux_hw_video_decoder.cpp`](../src/yacut/ffmpeg/linux_hw_video_decoder.cpp)、[`src/yacut/platform/linux/alsa_audio_output.cpp`](../src/yacut/platform/linux/alsa_audio_output.cpp)、[`src/yacut/platform/vulkan/vulkan_swapchain.cpp`](../src/yacut/platform/vulkan/vulkan_swapchain.cpp)
- **问题描述**：
  1. Linux Ubuntu 24.04 无头环境下的构建、单元测试、冒烟压测、ASan+UBSan+LSan、TSan 与 Fuzz 回归均已通过；但仍缺真实物理 Linux 宿主机（NVIDIA / Intel VA-API / 嵌入式 V4L2 / ALSA）的硬件加速（GPU/VA-API/NVDEC/V4L2/ALSA）实机验收与基准回归；
  2. Windows 端 Vulkan HDR10（`A2B10G10R10 + ST.2084`）与 scRGB SwapChain 协商已通过无头单测，但尚未接入真实物理 HDR 监视器完成视觉点亮验收；Windows 端新版基准测试也尚未复跑以补全内存与呈现遥测基线。

---

### `KI-06`（🟡 P1）：移动端与鸿蒙平台后端仅为目录与构建占位

- **涉及文件**：`src/yacut/platform/ios/CMakeLists.txt`、`src/yacut/platform/android/CMakeLists.txt`、`src/yacut/platform/ohos/CMakeLists.txt`
- **问题描述**：
  - 三个平台目录目前仅包含占位 `CMakeLists.txt`，尚未落地原生音频输出（AudioUnit / AAudio / OHAudio）、原生渲染 Surface（iOS Metal / Android Vulkan·GLES / OHOS XComponent）及平台硬编硬解（iOS VT 实机适配、Android `AMediaCodec` + `AHardwareBuffer`、鸿蒙 AVCodec Kit + `OH_NativeBuffer`）。

---

### `KI-07`（🟡 P1）：遮罩算子为透传占位，部分 NLE 表现力与草稿入口待补齐（2026-12-19 更新）

- **涉及文件**：[`src/yacut/editor/ops/effect_op.cpp`](../src/yacut/editor/ops/effect_op.cpp)、[`src/yacut/draft/draft_json_codec.cpp`](../src/yacut/draft/draft_json_codec.cpp)、[`src/yacut/draft/draft_anim_codec.cpp`](../src/yacut/draft/draft_anim_codec.cpp)、[`src/yacut/draft/draft_compiler.cpp`](../src/yacut/draft/draft_compiler.cpp)
- **已收口部分**：
  1. `eval_transition()` 与 `eval_effect()` 已共用 `execute_yafx_package()` 接入 `.yafx` Phase 1–5 自定义单/多 Pass GPU 管线与 Lua 5.4.7 参数脚本沙箱；
  2. 草稿加载/编解码模块（`draft_json_codec.cpp` / `draft_anim_codec.cpp` / `draft_compiler.cpp`）已支持 `track.transitions[]`、`clip.effects[]`、`params.effects[id]` L1 关键帧与 `bypass` 热更、单片段 Crop / 旋转 / 锚点 / 透明度 / 水平垂直镜像（`flip_x`/`flip_y`）、扩展混合模式（`params.clips[id].blend_mode`：`source_over`/`add`/`multiply`/`screen`/`overlay`/`soft_light`，Vulkan/Metal/CPU 全通）以及泛型 `core::AnimTrack<T>` 贝塞尔关键帧动画。
- **剩余缺口**：
  1. `eval_mask_apply()` 仍为直通占位，跨轨遮罩（`matte_source_track`）与调节层（`is_adjustment_layer`）尚未接入草稿与着色器；
  2. 仍缺少复合片段（`compound_clips`）草稿入口与文字/SRT·ASS 字幕轨。

---

### `KI-08`（✅ 已解决，2026-12-19 收口）：素材级 `.cube` IDT LUT、纯元数据色彩覆盖与 CPU LUT 兜底全端落地

- **涉及文件**：[`src/yacut/core/cube_lut.cpp`](../src/yacut/core/cube_lut.cpp)、[`src/yacut/draft/draft_json_codec.cpp`](../src/yacut/draft/draft_json_codec.cpp)、[`src/yacut/draft/draft_compiler.cpp`](../src/yacut/draft/draft_compiler.cpp)、[`src/yacut/editor/ops/op_context.cpp`](../src/yacut/editor/ops/op_context.cpp)、[`src/yacut/editor/ops/color_normalize_op.cpp`](../src/yacut/editor/ops/color_normalize_op.cpp)
- **收口结果**：
  1. 草稿 L3 `assets[id].idt`（`lut` / `output_transfer` / `output_primaries`）与 `assets[id].color_override`（`primaries` / `transfer` / `matrix` / `range`）已完成解析、序列化、相对路径解析与 `YACutEditor::dump_plan()` 输出；
  2. `core::bake_idt_cube_lut()` 在加载期一次性融合 EOTF + Bradford 3×3 色域矩阵为单个 `BakedColorLut3D`，经 `OpContext::resolve_asset_idt_lut()` / `resolve_asset_source_color()`（带并发防陈旧校验）注入 **GPU 与 CPU 双路径 `ColorNormalizeOp`**，支持同一时间线混剪不同相机 Log 素材及修正错误容器色彩标签。

---

### `KI-09`（🟢 P2）：移动端缺少无 OCIO 依赖的内置相机 Log 曲线与精简 RRT/ODT

- **涉及文件**：[`src/yacut/core/color_management.hpp`](../src/yacut/core/color_management.hpp#L6-L11)、[`src/yacut/core/color_management.cpp`](../src/yacut/core/color_management.cpp)
- **问题描述**：
  - 桌面端通过 OpenColorIO v2（BSD-3）获得完整 ACES 2.0 Studio/CG 相机 Log IDT 与 ODT；移动端跳过 OCIO 走 `BuiltinColorBackend`，当前仅覆盖 Bradford CAT 色域矩阵与外部 `.cube` 3D LUT，尚未内置不依赖 OCIO 的主流相机 Log 数学曲线与精简版 RRT/ODT。

---

### `KI-10`（🟢 P2，2026-12-19 更新）：WSOLA 变速不变调与 LUFS 响度归一化已落地，剩余自动闪避与 SIMD 混音

- **涉及文件**：[`src/yacut/core/dsp/time_stretcher.cpp`](../src/yacut/core/dsp/time_stretcher.cpp)、[`src/yacut/core/dsp/loudness.cpp`](../src/yacut/core/dsp/loudness.cpp)、[`src/yacut/editor/audio_pipeline.cpp`](../src/yacut/editor/audio_pipeline.cpp)、[`src/yacut/core/runtime/audio_mixer.cpp`](../src/yacut/core/runtime/audio_mixer.cpp)、[`src/yacut/editor/export_wav.cpp`](../src/yacut/editor/export_wav.cpp)
- **已收口部分（2026-12-19）**：
  1. 落地零依赖纯 C++20 多声道流式 WSOLA 变速不变调 `TimeStretcher`（0.25×–4.0×、周期 Hann COLA 窗 + 相位一致互相关）与片段级 `clip.preserve_pitch`（默认 `true`，正倒放与预览/导出一致，`false` 保留原线性插值变调）；
  2. 落地 ITU-R BS.1770-4 `LoudnessMeter`（K-加权、400ms/100ms 门控综合/瞬时/短期响度、4× 多相 FIR 过采样真峰值）、4× `TruePeakLimiter`（可选接入 `AudioMixer`）与 `YACutExporter` 两遍响度归一化（WAV 与复用封装导出支持 `target_lufs` 与 `true_peak_limit_dbtp` 默认 `-1.0 dBTP`）。
- **剩余缺口**：
  1. 背景音乐自动闪避（Audio Ducking）；
  2. 混音热路径 SIMD / `vDSP` 向量化加速。

---

### `KI-11`（🟢 P2）：WAV 导出仅支持 32-bit RIFF 头，超过 4 GB 溢出

- **涉及文件**：[`src/yacut/editor/wav_header.hpp`](../src/yacut/editor/wav_header.hpp)（`build_wav_header` / `data_u32`）、[`src/yacut/editor/export_wav.cpp`](../src/yacut/editor/export_wav.cpp)
- **问题描述**：
  - `build_wav_header()` 使用标准 32-bit `data_u32` 长度字段；导出超长高采样率多声道（如 48kHz 5.1 `f32le`）音频且总字节超过 4 GiB 时会发生 32-bit 长度溢出截断，尚未支持 RF64 扩展头或前置超限报错。

---

### `KI-12`（✅ 已解决，2026-12-19 收口）：`yacut-cli` 命令行、Draft v1 强校验器、音频感知与 Preset 体系已全部落地

- **涉及文件**：[`apps/yacut_cli/`](../apps/yacut_cli/cli_commands.cpp)、[`src/yacut/draft/draft_validator.cpp`](../src/yacut/draft/draft_validator.cpp)、[`src/yacut/editor/media_audio_analyze.cpp`](../src/yacut/editor/media_audio_analyze.cpp)、[`src/yacut/editor/presets.cpp`](../src/yacut/editor/presets.cpp)、[`docs/schema/draft.v1.schema.json`](schema/draft.v1.schema.json)、[`docs/draft_v1_schema_guide.md`](draft_v1_schema_guide.md)
- **收口结果**：
  1. 落地独立无头 `yacut` 可执行目标（`YACUT_BUILD_CLI=ON`），覆盖 `presets` / `doctor` / `--version` / `probe` / `inspect-video` / `extract-audio` / `validate` / `export` / `audio analyze` 子命令、统一 `--json` 结构化信封、JSONL 流式进度/结果事件与标准化退出码（`0`/`1`/`2`/`3`）；
  2. 落地 Draft v1 JSON Schema 2020-12、AI Agent 编写指南、纯 C++20 字段级校验器 `draft::validate_draft_json()`（JSON Pointer 路径定位、错误码、修复建议与可选素材/LUT 可达性检查）及单遍流式音频感知引擎 `editor::analyze_media_audio()`（LUFS / 4× True Peak / 波形峰值 / 静音段检测）；
  3. 落地 5 档 Workflow Preset、17 档 Export Preset 与 `validate_preset_compatibility()` Preflight 校验。

---

### `KI-13`（🟢 P2）：高阶 NLE 工程能力待补齐（断点续导 / 代理剪辑 / 增量编辑）

- **涉及文件**：[`src/yacut/editor/editor.hpp`](../src/yacut/editor/editor.hpp)、[`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)
- **问题描述**：
  1. 导出仅支持整段原子落盘，尚未实现基于 fMP4 / 关键帧分段合并的断点续导；
  2. `YACutEditor` 当前仅支持全量 `load(json)` 替换草稿，缺少面向交互式 UI 宿主的增量编辑命令 API 与 Undo/Redo 历史栈；
  3. 缺少 4K / 长 GOP 素材自动生成与切换代理媒体（Proxy Media）的机制；
  4. 真实极端脏素材（手机录屏剧烈 VFR、损坏帧恢复、超长多段 Edit List）仍需持续扩充回归测试集。
