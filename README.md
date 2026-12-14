# YACut.CLI (WIP)

**YACut.CLI** 目标是面向 AI Agent 的音视频剪辑引擎与 CLI 工具链：提供无 GUI 依赖的命令行接口，让 AI Agent 通过读写 JSON 草稿与调用命令完成素材探测、剪辑编排、基础转场、校验与导出。（完善中）

> **当前状态**：仓库已提供平台无关的引擎核心、Windows / macOS 桌面后端与预览程序；独立的 `yacut-cli` 命令行目标尚未提供（见 [roadmap](docs/roadmap.md) Milestone 2）。当前能力以 C++ API 与桌面预览形式使用。

## 构建与测试

### 依赖

- 支持 **C++20** 的编译器（GCC 13+ / Clang 16+ / MSVC 19.36+）
- **CMake >= 3.25**、**Ninja**
- **FFmpeg** 开发库

### 构建与运行桌面预览程序

```bash
cmake -S . -B build/preview -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build/preview
```

预览

```bash
# Windows
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/10-preview-video-embedded-audio-720p.json

# macOS
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/10-preview-video-embedded-audio-720p.json
```

快捷键：`Space` 播放/暂停、`S` 停止并回到开头、`R` 回到开头、`E` 后台导出 MP4（输出到 `exports/<文件名>_export.mp4`）、`M` 静音切换、`Left/Right` 后退/前进 1s。

## 跨平台设计

目标覆盖 Windows、macOS、iOS、Android、Linux 与 HarmonyOS NEXT / OHOS。

## 架构特点

- **协程与执行器**：以 C++20 协程串联各个处理阶段，配合统一执行器调度，简化多线程模型，减少显式锁与线程管理。
- **驱动模式**：采用拉模式驱动，并结合背压控制限制在途帧数，避免解码与渲染无节制堆积。
- **音视频管线**：整体偏函数式设计，解码、色彩、转场、合成、编码等算子组合，构成音视频工作流；特效算子目前为预留接口。
- **全链路任务可取消**：通过代次触发取消管线上的过期任务，提高响应速度和播控正确性。

## 许可证（Dual License）

Copyright © 2026 **Jiang Huan**. All rights reserved.

本项目采用 **GNU AGPLv3 + 商业授权** 双重许可（`AGPL-3.0-or-later OR LicenseRef-YACut-Commercial`）：

- **开源使用（[`LICENSE`](LICENSE)）**：遵循 **GNU Affero General Public License v3.0 或更高版本**。个人、学习、科研及遵守 AGPLv3 义务（含网络 / SaaS 开源义务）的商业项目均可免费使用。
- **商业闭源授权（[`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)）**：将本引擎集成到闭源桌面 / 移动端应用，或在闭源云端 / AI SaaS 中提供能力而不按 AGPLv3 开源上层代码时，需另行获取作者书面商业授权。
