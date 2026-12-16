# YACut.CLI (WIP)

**YACut.CLI** 目标是面向 AI Agent 的音视频剪辑引擎与 CLI 工具链：提供无 GUI 依赖的命令行接口，让 AI Agent 通过读写 JSON 草稿与调用命令完成素材探测、剪辑编排、基础转场、校验与导出。（完善中）

> **当前状态**：仓库已提供平台无关的引擎核心、Windows / macOS 桌面后端与预览程序；独立的 `yacut-cli` 命令行目标尚未提供（见 [roadmap](docs/roadmap.md) Milestone 2）。当前能力以 C++ API 与桌面预览形式使用。
>
> **近期重点**：正在**夯实音视频、图形与色彩底层支持能力**——系统补齐主流音视频编解码（AV1 / VP9 / ProRes、WAV / Opus / FLAC / AC-3 等通用解码）、10-bit 与 HDR（HLG / PQ / Dolby Vision 8.x）→ SDR 色调映射、硬件编解码与双许可合规底座。完整现状盘点、平台能力矩阵与优先级规划详见 [docs/media_support_audit.md](docs/media_support_audit.md)。

---

## 已完成能力

> 当前引擎核心与桌面端基础链路已打通并通过全量单元测试与对抗压测（详见 [docs/engine_smoke_stress_report.md](docs/engine_smoke_stress_report.md)）。

### 1. 引擎架构与运行时
- **C++20 协程与分层执行器**：以无栈协程（`Task` / `when_all`）串联解封装、解码、色转、合成、混音与编码阶段；配合线程池、轨道独立 Strand、专属单线程 GPU 执行器、独立音频线程池与预热/定时执行器，统一经 `run_on` 调度。
- **拉模式背压与全链路可取消**：采用空槽事件驱动拉模式 + `TokenAdmission` 背压限制在途帧数；通过 `EpochSource` 代次与 `CancelView` 在停播、Seek、草稿重建时毫秒级打断在途 IO 与解码（极端超时交由后台安全回收，杜绝强拆 UAF）。
- **统一编辑器与三门面热复用**：`YACutEditor` 持有终身稳定的 `player()` / `exporter()` / `grabber()` 门面，支持 `retarget` 原位热复用已打开的解码会话与离屏 GPU 渲染器，以及 `clone()` 轻量克隆并发（边播边后台导出）。
- **帧率参数化与按形态切换**：帧率通过 `EditorConfig::fps` 注入编辑器（默认 `30/1` 有理数帧率），切换 `Player` / `Exporter` 时可按目标配置独立覆写（如 30fps 预览、60fps 导出），`Grabber` 不受帧率影响。
- **跨平台解耦与后端注册**：核心层零平台 SDK 依赖，经 `BackendRegistry` 按平台动态发现硬解/GPU 渲染/图像解码等后端，不支持时自动平滑回落 FFmpeg 软解与 CPU 渲染。

### 2. 解封装与编解码正确性
- **统一时间轴与 DTS/PTS 同原点**：容器读取器按流级 `time_base` 精确计算非负呈现起点 `origin_`（消除微秒量化偏差，并防止音频负 priming 拉偏视频零点），统一将 `packet.dts` 与 `packet.pts` 锚定到同一原点，消除人为 `dts > pts` 与先 Seek 后首读错位；自动过滤音频内嵌封面图（`AV_DISPOSITION_ATTACHED_PIC`）。
- **Edit List 与编码延迟透传**：全链路透传 `AV_PKT_FLAG_DISCARD`（非关键帧 `elst` 预滚参考帧照常送入解码器维持 DPB/MDCT 状态，输出帧丢弃）、音频 `AV_PKT_DATA_SKIP_SAMPLES` 及流级 `initial_padding` / `trailing_padding` / `seek_preroll`，准确裁剪 AAC priming 样本。
- **长 GOP 与复杂码流治理**：支持 H.264 / HEVC（AVCC / HVCC / AnnexB）；基于 `KeyframeIndex` 实现同 GOP 正向免 Seek/Flush 续解；倒放支持有界帧/字节滑窗并在超长 GOP 下自动分段子窗口回退（防 OOM），兼容分层 B 帧、Open-GOP 与片尾 EOF 排空。
- **展示方向自动纠偏**：全链路解析容器 Display Matrix（90°/180°/270°、镜像翻转与 `rotate` 标签）及 SAR，确保手机竖拍素材在预览、抽帧与导出中方向一致。

### 3. 多轨编排、播控与音画同步
- **声明式草稿与多轨时间线**：支持 JSON 草稿加载与增量热重建，覆盖多视频轨、多音频轨、静态图片轨（WIC / ImageIO / FFmpeg）、片段变速、倒放、画中画（变换/透明叠加）、同轨交叠叠化转场（`dissolve`）、音频淡入淡出、离线占位片段与 `EffectParamsVersion` 参数热更新。
- **播控与连续 Scrub**：支持播放/暂停/停止/Seek/循环、异步预热（`prepare`）、`PlayerProgress` 进度推送以及速度自适应的连续拖动（`ScrubPlanner` 在慢拖精确帧与快拖关键帧间自动切换）。
- **硬件主时钟 AV Sync 与防漂移**：`PlaybackClock` 在实时播放期由音频硬件回调接管主时钟（自动扣除声卡/蓝牙延迟、静音期保持晶振锁定、断流平滑回落墙钟、片尾排空硬件缓冲）；音频解码窗对 ±2ms 外的正向空洞自动补静音、负向重叠自动截断，防止静默漂移。

### 4. 色彩科学与 GPU 渲染管线
- **跨后端色彩数学单一事实源（SSOT）**：Metal / Vulkan / CPU 共享统一的 YUV↔RGB 矩阵（BT.601 / BT.709 / BT.2020 NCL × Limited / Full）、D65 CIE xy 线性色域转换矩阵（BT.601 / BT.709 / Display P3 / BT.2020）以及精确区分 sRGB 与 BT.709 的 EOTF/OETF 曲线。
- **线性预乘工作空间**：桌面端默认采用 `RGBA16F` 线性预乘 Alpha 工作空间（移动端默认 8-bit，可通过 `WorkingPrecision` 显式指定），避免半透明叠加发暗与色带问题。
- **多后端 GPU 渲染与零回读呈现**：
  - **macOS（Metal）**：支持 Apple VideoToolbox 硬件视频解码与 `CVPixelBuffer → CVMetalTextureCache` 零拷贝导入、GPU 色转与多轨合成、`CAMetalLayer` 零回读上屏。
  - **Windows（Vulkan）**：支持 GPU 色转与多轨合成、零回读 Vulkan SwapChain（Timeline Semaphore 同步）以及显示器 ICC Profile 3D LUT 色彩管理。
  - **CPU 兜底**：提供 AVX2 / NEON SIMD 与 Scalar 完整实现，兼容无 GPU / 无头服务器环境。

### 5. 离线导出、抽帧与素材探测
- **离线导出（`YACutExporter`）**：支持 MP4（H.264 + AAC，支持 `fast_start`）与纯音频（M4A / WAV）导出；支持分辨率预设、自定义有理帧率、构图 `FillMode`、码率/质量档位、GPU `RGBA→NV12` 回读、运行中取消与 `.part` 临时文件原子重命名落盘。
- **感知与抽帧（C++ API）**：提供 `probe_media`（对外统一 `[0, duration)` 坐标系，隐藏底层容器 `start_time` 细节）、`YACutGrabber`（草稿多轨单帧/批量流水/异步抽帧与 Contact Sheet 网格拼图）、轻量独立的 `MediaGrabber`（单视频免多轨开销抽帧、支持 `GrabTolerance` 容差短路与关键帧扫描导出）以及 `extract_audio` 音频提取。
- **桌面原生后端**：已落地 Windows（Vulkan / GDI / WIC / WASAPI）与 macOS（Metal / VideoToolbox / ImageIO / CoreAudio）后端及预览程序。

---

## 未完成与规划中

以下列出尚未落地、以及上述大模块中**尚未 100% 完成**的缺口（完整阶段规划见 [docs/roadmap.md](docs/roadmap.md)，音视频/图形/色彩支持盘点与合规评估见 [docs/media_support_audit.md](docs/media_support_audit.md)，历史问题追踪见 [docs/known_issues.md](docs/known_issues.md)）：

### 1. `yacut-cli` 命令行与 Agent 协议（未开始）
- 独立 `yacut-cli` 可执行目标与核心子命令：`probe`、`inspect-video`、`extract-audio`、`validate`、`export`。
- 统一 `--json` / JSON Lines 结构化进度与错误码协议、字段级草稿强校验器（Draft Validator）与版本化 `draft.schema.json`。
- 面向 Agent 的基础音频感知：`audio analyze`（波形峰值包络、LUFS 响度、静音段检测）。

### 2. 色彩科学与渲染管线优化（解码与 HDR→SDR 已落地，以下待补齐）
- **完整 10-bit HDR 直通预览、导出与 3D LUT**：当前 10-bit（`P010`/`YUV*10LE`/`YUVA*10LE`）、ProRes（422/4444 Alpha）及 HDR（PQ / HLG / Dolby Vision 8.x）解码与 BT.2390 HDR→SDR 合成已落地；后续补齐无特效 HDR 直通上屏（Vulkan HDR10 SwapChain / Metal EDR）、10-bit HDR 导出（含 `mdcv`/`clli` 写盘）及外部 `.cube` 3D LUT 加载。
- **基于输出约束的反向分辨率推导（Demand-Driven Resolution Back-Propagation）**：依据输出画布分辨率与各轨图层变换（如画中画缩放比例），自底向上反推并限制上游轨道输出纹理分辨率，显著降低多轨 4K 场景下的显存占用与内存带宽。

### 3. 特效、转场与 NLE 表现力（部分完成，以下待补齐）
- **特效脚本化与动态 Shader 管线（Scriptable Effects & Dynamic Shader Reflection）**：当前 `EffectOp` / 蒙版算子仍为透传占位；待落地独立 Effect 组件，支持脚本化驱动参数与逻辑、运行时动态解析 Shader 元数据（Uniform / 纹理槽位反射）与多 Pass 渲染图编排，以及 `yacut-effect` 生产 CLI（多目标 Shader 编译校验、无头预览验收、`.mfx` Fat Bundle 打包）。
- **关键帧与曲线动画系统（Keyframe Animation & Bezier Easing）**：支持位移、缩放、旋转、锚点、透明度、裁剪、音量及特效参数的多关键帧插值与自定义贝塞尔缓动曲线。
- **转场、构图、字幕与复合片段**：扩充转场库（当前 `TransitionOp` 仅实现 `dissolve` 叠化）；补齐单片段裁剪（Crop）、水平/垂直镜像（Flip）、片段级 `FillMode`；文字与 SRT/ASS 字幕轨（CJK 字体排版/描边/阴影/背景框）；复合片段（Compound Clip）。

### 4. 视觉抠像与运动跟踪（VFX & CV，未开始）
- **色度抠像与智能抠图（Chroma Key & Video Matting）**：支持绿幕/蓝幕色度抠像（含溢色抑制 Spill Suppression 与边缘羽化）以及基于视觉模型的人像/主体智能抠图（Alpha Matting）。
- **运动跟踪（Motion Tracking / Point & Planar Tracking）**：支持点跟踪与平面跟踪，实现贴纸、字幕、马赛克或局部特效随画面主体运动自动绑定。

### 5. 编解码与硬件加速（桌面与嵌入式 Linux 已落地，以下待补齐）
- **移动端与鸿蒙硬件编解码**：桌面端已完成 Apple VideoToolbox（H.264/HEVC 8&10-bit/AV1 探测）、Windows（D3D11VA + NVENC/QSV/AMF/MF）、Linux（NVDEC/NVENC/VA-API/V4L2 M2M）及 `YACUT_ALLOW_GPL_CODECS` 许可分流软编（SVT-AV1/OpenH264）；Android（MediaCodec）、HarmonyOS（AVCodec Kit）与 iOS 实机验证待补齐。
- **跨平台外部纹理零拷贝直通**：目前仅 macOS VideoToolbox + `CVPixelBuffer` 落地；Windows（D3D11-Vulkan 共享纹理）、Android（`AHardwareBuffer`）、HarmonyOS（`OH_NativeBuffer`）、Linux（DMA-BUF）硬解/硬编零回读直通待补齐。
- **极端脏素材回归**：真实手机录屏 VFR（变帧率）、损坏帧恢复、超长多段 Edit List 等持续压测加固。

### 6. 专业音频处理与语音智能（部分完成，以下待补齐）
- **语音识别与语音合成（STT / ASR & TTS）**：集成语音转文字（STT，含词级时间戳，支撑自动字幕生成与按文稿/语义剪辑）与文本转语音（TTS，支撑配音与旁白生成）。
- **专业音频 DSP**：**变速不变调（Time-Stretch / Pitch Preservation）**（当前变速会变调）、响度归一化（LUFS Normalize）、软限幅防爆音（Limiter）、背景音乐自动闪避（Audio Ducking）、SIMD / `vDSP` 混音优化与独立音频处理 CLI。

### 7. 跨平台原生落地与高阶工程能力（未开始）
- **移动端与更多平台后端**：`platform/{ios,android,ohos}` 目前仅为目录与构建占位，需补齐各端原生音频（AudioUnit / AAudio / OHAudio）、Surface/渲染与硬编硬解实现；Linux 原生音频输出（PipeWire/ALSA）与宿主机回归待补齐。
- **广色域 / HDR 直通与 ACES 色彩管理工作空间**：当前工作空间精度已支持 `RGBA16F` 线性浮点与 `BGRA8` 可选及自动回退，色域固定为 `BT.709`（HDR 入口经 BT.2390 映射）；后续规划在 `EditorConfig` 开放工程级工作色域：
  - **广色域 / HDR 直通档**：`Linear Display P3` / `Linear Rec.2020`（`RGBA16F`），支持原生 HDR 直通预览与 10-bit PQ/HLG 导出；
  - **专业 ACES 流程档**：`IDT`（Log/广色域素材入图）→ **`ACEScg`（AP1 线性，强制 `RGBA16F`、不可静默退回 8-bit 截断）**，调色节点内按需 `ACEScg ↔ ACEScct`（AP1 对数）→ 管线末端统一执行 `RRT + ODT`（Rec.709 / P3 / Rec.2020 PQ·HLG）。
- **高阶 NLE 工程能力**：增量编辑命令 API 与 Undo/Redo、4K/长 GOP 自动代理剪辑（Proxy Media）、导出断点续导。

---

## 构建与测试

### 依赖

- 支持 **C++20** 的编译器（GCC 13+ / Clang 16+ / MSVC 19.36+）
- **CMake >= 3.25**、**Ninja**
- **FFmpeg** 开发库

### 构建与运行

```bash
cmake -S . -B build/preview -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build/preview
```

运行单元测试（含核心单测与引擎压测套件）：

```bash
ctest --test-dir build/preview --output-on-failure
```

运行桌面预览（默认 30fps，支持 `--fps <n>`、`--size <宽x高>`、`--cpu` 覆盖）：

```bash
# Windows
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/10-preview-video-embedded-audio-720p.json

# macOS
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/10-preview-video-embedded-audio-720p.json
```

快捷键：`Space` 播放/暂停、`S` 停止并回到开头、`R` 回到开头、`E` 后台导出 MP4（输出到 `exports/<文件名>_export.mp4`）、`M` 静音切换、`Left/Right` 后退/前进 1s。

## 跨平台设计

目标覆盖 Windows、macOS、iOS、Android、Linux 与 HarmonyOS NEXT / OHOS（当前已落地 Windows / macOS，其余平台为架构预留与规划）。

## 许可证（Dual License · 临时）

> **说明**：本项目目前仍处于开发中，出于现阶段考量暂设以下临时许可限制，后续随项目成熟可能调整。

Copyright © 2026 **Jiang Huan**. All rights reserved.

本项目采用 **GNU AGPLv3 + 商业授权** 双重许可（`AGPL-3.0-or-later OR LicenseRef-YACut-Commercial`）：

- **开源使用（[`LICENSE`](LICENSE)）**：遵循 **GNU Affero General Public License v3.0 或更高版本**。个人、学习、科研及遵守 AGPLv3 义务（含网络 / SaaS 开源义务）的商业项目均可免费使用。
- **商业闭源授权（[`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)）**：将本引擎集成到闭源桌面 / 移动端应用，或在闭源云端 / AI SaaS 中提供能力而不按 AGPLv3 开源上层代码时，需另行获取作者书面商业授权。
