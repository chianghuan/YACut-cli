# YACut.CLI (WIP)

**YACut.CLI** 是一套面向 AI Agent 的跨平台音视频剪辑引擎、C++20 SDK 与无头 CLI 工具链：让 AI Agent 通过读写 JSON 草稿与调用命令行，完成素材探测、音频分析、多轨剪辑、特效转场、文字字幕、预检校验与硬件加速导出。

> **核心文档**：[演进路线图](docs/roadmap.md) · [交付与发布](docs/delivery_and_release.md) · [跨平台生命周期与断点续导](docs/lifecycle_and_recovery_design.md) · [iOS 工程与 SDK](proj/iOS/README.md) · [Android 工程与 SDK](proj/Android/README.md) · [草稿 Schema 与编写指南](docs/draft_v1_schema_guide.md) · [字幕与字体](docs/subtitle_and_font_design.md) · [特效资源包 `.yafx`](docs/effect_package_design.md) · [外部算法插件](docs/external_plugin_design.md) · [高级调色](docs/advanced_color_grading_design.md) · [算法与平台许可矩阵](docs/platform_av_algorithm_matrix.md) · [色彩管理](docs/color_management.md) · [格式与合规矩阵](docs/media_format_support_matrix.md) · [审片台需求](docs/preview_reviewer_requirements.md) · [性能基准](benchmarks/README.md) · [已知问题](docs/known_issues_2026-12-17.md)

---

## 已支持

### 引擎与多轨编排
- C++20 协程异步管线、`YACutEditor`（`player` / `exporter` / `grabber` 三门面热复用与并发克隆）、硬件主时钟音画同步、连续 Scrub 优化与全链路可取消。
- 三段式声明式草稿（Draft v1：L3 素材 / L2 轨道 / L1 参数热更）、JSON Schema 2020-12 与字段级校验器。
- 多视频/音频/图片/动图/文字/字幕轨合成：位移、缩放、旋转、锚点、透明度、镜像翻转、四边裁剪、6 种混合模式、泛型关键帧与关键帧曲线、变速/倒放、线程安全包围盒与点击拾取（`hit_test`）。
- **跨平台生命周期与硬件资源恢复（L1–L4）**：统一 `YACutEditor::{suspend, resume_player, replace_surface, trim_memory}` 与运行时事件回调，覆盖 L1 硬解/音频/Swapchain 静默自愈、L2 Surface 热替换、L3 轻/深挂起及 L4 GPU Device Lost 全栈重建（iOS / Android / macOS / Windows / Linux 已落地，详见 [docs/lifecycle_and_recovery_design.md](docs/lifecycle_and_recovery_design.md)）。
- **分段断点无损续导（Segment-Checkpoint Export）**：`YACutExporter::{pause_and_checkpoint, start_from_checkpoint, discard_checkpoint}` 支持 GOP 边界封口、`ExportCheckpoint` JSON 持久化、规范化整份草稿与外部资产元数据 SHA-256 指纹校验、无损 PCM 中间件单次 AAC 拼接与 2-Pass LUFS 缓存（未中断路径零额外开销）。

### 格式、编解码与矢量动效
- 容器与视频编解码：MP4 / MOV / MKV / WebM / M4A / MP3 / WAV；H.264 / HEVC（8/10-bit）/ AV1 / VP9 / VP8 / ProRes（含 4444 Alpha）/ MJPEG 等；容器旋转（Display Matrix）与 Edit List 自动纠偏。
- 静态图与矢量动效：PNG / JPEG / WebP（含 Alpha）/ HEIC / AVIF / GIF / APNG / Animated WebP，以及内置 MIT **ThorVG** 解码的 **SVG 与 Lottie**。
- 带 Alpha 透明视频导出：ProRes 4444 / 4444 XQ、WebM / MKV VP9 Alpha、macOS HEVC Alpha。

### 色彩管理与 GPU 渲染
- 跨 Metal / Vulkan / CPU 一致的线性预乘 Alpha 工作空间（桌面默认 `RGBA16F`），支持 `BT.709` / `Display P3` / `BT.2020 HDR`（PQ / HLG + BT.2390 色调映射）与 **ACES 2.0**（`aces_cg` + 桌面端 OpenColorIO v2）。
- 素材级 IDT `.cube` 3D LUT、色彩元数据覆盖、无头图片 ICC v2/v4 解析、10-bit HDR 监视器直通预览（Metal EDR / Vulkan HDR10·scRGB）及 `mdcv`/`clli` 导出。

### 文字与字幕引擎
- 自包含商用合规字库栈（FreeType + HarfBuzz + SheenBidi + libunibreak + ThorVG COLRv1），零系统字体重依赖；支持 CJK / RTL / BiDi 混排、描边、阴影、背景框、局部富文本 `spans[]` 与逐字动效 `animators[]`。
- 两段式渲染：轨道文字经 `TextRenderOp`（`native_size` + 片段级 `x`/`y`/`scale`/`rotation`/`opacity` 关键帧动画 + Multi-Outlet 局部区间 `.yafx` 与整段 `.yafx` 叠加）进入工作空间任意 `layer`；字幕轨经 Post-ODT 显示光（203 nits）在 Vulkan / Metal / CPU 终端与 `YACutGrabber` 叠加。
- 支持 SRT / WebVTT / ASS / ASR 词级 JSON 解析序列化、字体版权静态校验、`burn_in`（默认）/ `soft_mux` / `none` 导出与旁挂 `.srt` / `.vtt` / `.ass`（示例草稿 `tests/data/drafts/23–28`，如 [`26-preview-text-yafx-and-subtitle-720p.json`](tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json)）。

### 特效与转场（`.yafx`）
- 声明式轨道转场（`track.transitions[]`，含 `handle` / `ripple` / `overflow` 与伴随音频淡化）及单片段滤镜（`clip.effects[]`）。
- 跨平台 `.yafx` 动态资源包：离线 SPIR-V / MSL 打包与加载期校验、Lua 5.4.7 纯函数脚本沙箱、Multi-Pass 声明式 GPU 编排、L1 关键帧热更与 `bypass`。

### 音频处理
- 主流音频编解码（AAC / MP3 / WAV / FLAC / Opus / ALAC / AC-3 等）、多声道下混与坏轨静音降级。
- WSOLA 变速不变调（`preserve_pitch`）、ITU-R BS.1770-4 两遍响度归一化（LUFS）、4× True Peak 砖墙限幅与 C1 软限幅。
- 单遍流式音频分析（LUFS / True Peak / 波形峰值 / 静音段检测）。

### 无头 CLI、SDK 与平台后端
- 独立 `yacut` CLI：`presets`、`doctor`、`--version`、`probe`、`validate`、`inspect-video`（单帧 / 批量 / Contact Sheet / 关键帧）、`extract-audio`、`audio analyze`、`export`（统一 `--json` / JSONL 协议，5 档 Workflow + 17 档 Export Preset，含 `--subtitles` / `--subtitle-codec` / `--subtitle-sidecar` / `--subtitle-tracks`）。
- 桌面与 Linux 后端：macOS（Metal / VideoToolbox / AudioToolbox / CoreAudio）、Windows（Vulkan / D3D11VA / NVENC·QSV·AMF·MF / WASAPI）、Linux（Vulkan / NVDEC·VA-API·V4L2 M2M / ALSA·PipeWire），支持外部显存零拷贝直通与无 GPU CPU 兜底。
- **iOS 15+ 原生后端、模块化 SDK 与 Preview App**：复用 `platform/apple/` Metal / VideoToolbox / AudioToolbox / ImageIO 并补齐 `platform/ios/`（`CAMetalLayer` 上屏与 `IosAudioOutput`）；提供 [`proj/iOS/YACut.xcworkspace`](proj/iOS/README.md)、模块化 ObjC/Swift `YACut.framework`（支持 Swift `import YACut` 与 `YACut.xcframework` 双切片分发）及纯 Swift `YACutPreview` App（含生命周期恢复、退后台 `beginBackgroundTask` 断点续导与 `render.*`/`audio.*` + `YACutPerfMetric` 性能监控）。
- **Android 8.0+ 原生后端、模块化 Kotlin/JNI SDK 与 Compose Preview App**：支持 API 26+（`minSdk=26`、`compileSdk=35`、`arm64-v8a` 16KB 页对齐），落地 `src/yacut/platform/android/`（`AndroidVideoSurface` `VK_KHR_android_surface` 零回读 Vulkan 上屏 + `ANativeWindow_lock` CPU 回退、`AAudioOutput` 低延迟音频与断连自愈、`MediaCodecVideoDecoder`/`MediaCodecVideoEncoder` 及纯 LGPL FFmpeg 自动回落）；提供 [`proj/Android/`](proj/Android/README.md)（`:yacut-sdk` Kotlin/JNI AAR + `:app` Jetpack Compose Preview App，含生命周期恢复、断点续导与 `render.*`/`audio.*` + `YACutPerfMetric` 性能 HUD），由 `scripts/android/build-ffmpeg-android.sh` 自动交叉编译纯 LGPL FFmpeg 7.1.1（`YACUT_ALLOW_GPL_CODECS=OFF`）。
- 桌面基础预览程序（`macos_preview` / `windows_preview`）、单目标 C++20 SDK（`YACut::yacut`）、10 档 CMake Presets（含 `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`）、Sanitizers / Fuzz / `clang-tidy-diff` / `jscpd` 门禁与性能基准套件。

---

## 正在开发

### 编辑表现力与视觉智能
- 高阶文字模板包（底图动效 + Lua 编排）。
- 跨轨遮罩（Track Matte）、调节层（Adjustment Layer）、曲线变速（`speed_curve`）与复合片段（Compound Clip）。
- 360° 全景 Reframe 虚拟运镜与更多 `.yafx` 转场 / 滤镜资产库。
- 高阶色彩与直方图调色（[初步设计](docs/advanced_color_grading_design.md)）：色阶/曲线、参考帧色彩匹配（Shot Match）、关键帧与 2-Pass 防闪烁动态直方图调色、局部对比度去雾（CLAHE）。
- Chroma Key 色度抠像（绿/蓝幕键控、Despill 溢色抑制、边缘羽化与垃圾遮罩）、AI 智能抠图与运动跟踪（点跟踪 / 平面跟踪）。

### AI 工具链与审片体验
- AI 特效生产 CLI（`yacut-effect`：编译校验 / 无头预览 / 一键打包 `.yafx`）。
- 语音识别（STT 词级时间戳）与语音合成（TTS）。
- 轻量热重载审片台（`--watch` 热重载、逐帧步进、画布点选拾取、打点批注、安全区与 A/B 对比）。

### 音频与容器增强
- 背景音乐自动闪避（Audio Ducking）、混音热路径 SIMD / `vDSP` 加速与独立音频处理 CLI。
- 超 4 GB WAV 的 RF64 支持。

### 跨平台与高阶工程能力
- 音视频外部算法插件通路（[设计文档](docs/external_plugin_design.md)）：经 `BackendRegistry` 注入外部视频/音频处理插件，原生纳入 `RenderPlan` / `AudioPipeline` 调度、取消与延迟补偿流水线（支撑自研/第三方 AI 抠像、降噪、人声分离与母带处理）。
- 鸿蒙 NEXT 原生后端（渲染、音频与硬编硬解）、Android 进阶零拷贝优化（`AHardwareBuffer` 外部纹理零拷贝 / `AImageDecoder`）及移动端无 OCIO 精简相机 Log / RRT·ODT。
- Linux 物理 GPU 硬件回归、Windows 物理 HDR 显示器验收与极端 VFR 脏素材加固。
- 增量编辑命令 API 与 Undo/Redo、代理剪辑（Proxy Media）。

---

## 构建与使用

### 依赖
- **C++20** 编译器（GCC 13+ / Clang 16+ / MSVC 19.36+）
- **CMake >= 3.25**、**Ninja**
- **FFmpeg** 开发库
- **OpenColorIO v2**（可选，BSD-3；桌面端 `YACUT_ENABLE_OCIO=ON` 自动启用 ACES 2.0，发版预设默认强制校验）

### 构建与测试

```bash
cmake -S . -B build/preview -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build/preview
ctest --test-dir build/preview --output-on-failure
```

支持 `CMakePresets.json`（共 10 档：`dev` / `release-agpl` / `release-commercial` / `asan-ubsan` / `tsan` / `fuzz` / `windows-msvc` / `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`）与单目标 C++20 SDK（`find_package(YACut CONFIG REQUIRED)` 链接 `YACut::yacut`），详见 [docs/delivery_and_release.md](docs/delivery_and_release.md)。

### 桌面预览

```bash
# macOS
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/17-preview-yafx-burn-wipe-720p.json

# Windows
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/17-preview-yafx-burn-wipe-720p.json
```

快捷键：`Space` 播放/暂停、`S` 停止回开头、`R` 回开头、`E` 后台导出 MP4、`M` 静音、`D` 打印当前 `RenderPlan`、`Left/Right` 后退/前进 1s。

### iOS 15+ SDK 与预览 App

```bash
# Xcode 打开 Workspace（选择 YACutPreview Scheme 直接 ⌘R）
open proj/iOS/YACut.xcworkspace

# 命令行编译并在 iOS 模拟器启动 YACutPreview
./scripts/ios/build-ios-preview.sh --sim --run

# 打包双切片分发版 YACut.xcframework（build/ios-xcframework/YACut.xcframework）
./scripts/ios/build-ios-preview.sh --xcframework --release
```

详见 [proj/iOS/README.md](proj/iOS/README.md)。

### Android 8.0+ SDK 与预览 App

```bash
# Android Studio 直接打开 proj/Android（默认使用 SDK CMake 3.31.6、NDK 28.2.13676358）

# 命令行一键构建 :yacut-sdk AAR 与 :app Debug APK（自动交叉编译纯 LGPL FFmpeg）
./scripts/android/build-android-preview.sh

# 构建并通过 adb 安装启动到已连接真机/模拟器
./scripts/android/build-android-preview.sh --run

# 仅打包对外分发用 :yacut-sdk Release AAR（arm64-v8a，16KB 页对齐）
./scripts/android/build-android-preview.sh --sdk-only --release

# 独立验证 C++20 核心 Android 交叉编译（CMake Preset）
./scripts/android/build-ffmpeg-android.sh --abi arm64-v8a
cmake --preset android-arm64 && cmake --build --preset android-arm64
```

详见 [proj/Android/README.md](proj/Android/README.md)。

### `yacut` 无头 CLI

所有子命令支持 `--json` 结构化输出，退出码：`0` 成功 / `1` 运行时错误 / `2` 参数或 Preset 错误 / `3` 草稿或预检校验失败。

```bash
# 查看 Preset 与环境检查
./build/host/apps/yacut_cli/yacut presets --json
./build/host/apps/yacut_cli/yacut doctor --json

# 探测元数据与抽帧拼图
./build/host/apps/yacut_cli/yacut probe tests/data/media-720p/BigBuckBunny-720p-av.mp4 --json
./build/host/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o sheet.jpg --contact-sheet 3x2 --json

# 提取音频与音频分析（LUFS / True Peak / 静音段 / 波形）
./build/host/apps/yacut_cli/yacut extract-audio tests/data/media-720p/BigBuckBunny-720p-av.mp4 -o speech_16k.wav --json
./build/host/apps/yacut_cli/yacut audio analyze tests/data/media-720p/BigBuckBunny-720p-av.mp4 --silence-db -40 --min-silence-ms 300 --json

# 校验草稿并离线导出（--json 输出 JSONL 流式进度）
./build/host/apps/yacut_cli/yacut validate tests/data/drafts/10-preview-video-embedded-audio-720p.json --preset web_compat_h264 --json
./build/host/apps/yacut_cli/yacut export tests/data/drafts/10-preview-video-embedded-audio-720p.json -o out.mp4 --preset web_compat_h264 --json
```

### 性能基准测试

```bash
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_BENCHMARKS=ON -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_DESKTOP_PREVIEW=OFF
cmake --build build/bench --target yacut_benchmark
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal > build/bench/current.json
python3 benchmarks/scripts/compare_bench.py benchmarks/baselines/macos-arm64-m1max-metal.json build/bench/current.json
```

---

## 许可证（Dual License · 临时）

> **说明**：本项目处于开发中，当前双许可设置主要出于阶段性考量及音视频编解码器许可（GPL/LGPL 边界）与专利合规需要，后续可能随依赖治理完善调整。

Copyright © 2026 **Jiang Huan**. All rights reserved.

采用 **GNU AGPLv3 + 商业授权** 双重许可（`AGPL-3.0-or-later OR LicenseRef-YACut-Commercial`）：

- **开源使用（[`LICENSE`](LICENSE)）**：遵循 **GNU AGPLv3**，开发/开源构建默认开启 `YACUT_ALLOW_GPL_CODECS=ON`。
- **商业闭源授权（[`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)）**：集成到闭源桌面/移动端或闭源 SaaS 时需获取作者书面商业授权；商业闭源分发必须启用 `-DYACUT_ALLOW_GPL_CODECS=OFF` 并动态链接纯 LGPL FFmpeg（优先原生硬件编解码，软编兜底走 `SVT-AV1` / `libvpx` / `OpenH264`）。
