# YACut for AI Agents — Install, Build & CLI Reference

> 返回首页：[简体中文 README](../README.md) · [English README](../README.en.md)
>
> **Agent Shortcut**: This file contains everything needed to install dependencies, build `yacut` CLI & SDK from source, install the companion [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin), run CLI commands, preview drafts, and run tests/benchmarks.

---

## 0. 安装 YACut Agent Plugin（可选但推荐） / Install Companion Agent Plugin

如果用户希望在本地 AI Agent（Antigravity / WorkBuddy / 豆包办公 / Claude Code / Cursor / Codex / Gemini CLI / Trae / OpenClaw 等 14 个生态）中获得完整剪辑 Skill、审美护栏与 **YACut Review Deck** 审片台，请同时获取并按照 [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin) 的说明安装插件：

For full Agent Skills, editorial craft guardrails, and the live **YACut Review Deck** across 14 local Agent ecosystems, also clone and install [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin):

```bash
git clone https://github.com/chianghuan/YACut-plugin.git
# Follow the platform-specific installer / instructions in YACut-plugin/README.md
```

---

## 1. 安装依赖并从源码构建 / Install Dependencies & Build from Source

需要 **C++20** 编译器（Clang 16+ / GCC 13+ / MSVC 19.36+）、**CMake >= 3.25**、**Ninja**、**FFmpeg** 开发库（桌面端可选 **OpenColorIO v2** 开启 ACES 2.0）。

Requires a **C++20** compiler (Clang 16+ / GCC 13+ / MSVC 19.36+), **CMake >= 3.25**, **Ninja**, and **FFmpeg** dev libraries (optional **OpenColorIO v2** on desktop for ACES 2.0).

```bash
# macOS (Homebrew)
brew install cmake ninja pkg-config ffmpeg opencolorio

# Ubuntu / Debian
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
  libavformat-dev libavcodec-dev libavutil-dev libswresample-dev libswscale-dev \
  libopencolorio-dev libvulkan-dev glslang-tools libasound2-dev

# Windows (MSVC 19.36+ / VS 2022 + Ninja + CMake + FFmpeg via vcpkg or prebuilt)
# Use the built-in `windows-msvc` preset in CMakePresets.json
```

```bash
# Configure & Build (Desktop CLI + Preview)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build

# Verify CLI installation & environment
./build/apps/yacut_cli/yacut doctor --json
```

---

## 2. 30 秒跑通 CLI 闭环（探测 → 校验 → 导出） / 30-Second CLI Workflow

```bash
# 1) 查看素材元数据（分辨率、帧率、旋转、HDR 色彩、音轨）
#    Inspect media metadata (resolution, fps, rotation, HDR color, audio streams)
./build/apps/yacut_cli/yacut probe tests/data/media-720p/BigBuckBunny-720p-av.mp4 --json

# 2) 校验声明式草稿与导出预设兼容性
#    Validate a declarative draft against an export preset
./build/apps/yacut_cli/yacut validate tests/data/drafts/10-preview-video-embedded-audio-720p.json --preset youtube_1080p_sdr --json

# 3) 离线导出成片（JSONL 流式输出进度）
#    Export offline (streams JSONL progress)
./build/apps/yacut_cli/yacut export tests/data/drafts/10-preview-video-embedded-audio-720p.json -o out.mp4 --preset youtube_1080p_sdr --json
```

### 最小声明式草稿与 SDK 内嵌调用 / Minimal `draft.json` & Embedded SDK CLI

```json
{
  "version": 1,
  "canvas": { "width": 1280, "height": 720 },
  "assets": {
    "v1": { "path": "BigBuckBunny-720p-av.mp4" }
  },
  "tracks": [
    {
      "id": "main",
      "name": "Main Video",
      "kind": "video",
      "clips": [
        {
          "id": "c1", "type": "video", "asset": "v1", "layer": 0,
          "timeline": { "start": 0, "end": 5000 },
          "source": { "in": 0 }
        }
      ]
    }
  ]
}
```

```cpp
// 在移动端 / 桌面端 App 进程内直接执行同协议 CLI 会话（无需子进程）
// Run the same CLI protocol in-process inside a mobile/desktop app (no subprocesses)
yacut::cli::CliSession session({.working_dir = workspace, .sandbox_root = workspace, .default_json = true});
auto res = session.run_command("export draft.json -o out.mp4 --preset youtube_1080p_sdr");
```

---

## 3. `yacut` CLI 常用命令 / Common `yacut` CLI Commands

所有子命令支持 `--json` 结构化输出，退出码：`0` 成功 / `1` 运行时错误 / `2` 参数或预设错误 / `3` 草稿或预检校验失败 / `4` 已取消。

All subcommands support `--json` structured output. Exit codes: `0` success / `1` runtime error / `2` invalid arguments or preset / `3` draft or preflight validation failure / `4` cancelled.

```bash
# 环境自查与预设列表 / Environment diagnostics & preset listing
./build/apps/yacut_cli/yacut doctor --json
./build/apps/yacut_cli/yacut presets --json

# 抽帧拼图（Contact Sheet）供多模态大模型看片 / Contact sheet for multimodal LLM video inspection
./build/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o sheet.jpg --contact-sheet 3x2 --json

# 抽离 16 kHz 音频（供 ASR）与静音/响度分析 / Extract 16 kHz audio (for ASR) & silence/loudness analysis
./build/apps/yacut_cli/yacut extract-audio tests/data/media-720p/BigBuckBunny-720p-av.mp4 -o speech_16k.wav --json
./build/apps/yacut_cli/yacut audio analyze tests/data/media-720p/BigBuckBunny-720p-av.mp4 --silence-db -40 --min-silence-ms 300 --json

# 启动内置 Web 审片台后端 / Launch built-in Web Review Deck daemon (for YACut-plugin MCP Bridge or browser review)
./build/apps/yacut_cli/yacut preview-server --draft draft.json --static-html preview.html --idle-timeout-sec 60

# 校验并导出 Coding Video 示例 / Validate & export the Coding Video showcase
./build/apps/yacut_cli/yacut validate examples/indicator-2026-econ/draft.json --resource-root examples/indicator-2026-econ --json
./build/apps/yacut_cli/yacut export examples/indicator-2026-econ/draft.json --resource-root examples/indicator-2026-econ -o indicator_1080p.mp4 --preset youtube_1080p_sdr --json
```

---

## 4. 启动实时预览（桌面 / iOS / Android） / Launch Live Preview

```bash
# macOS 桌面预览（Windows 为 build/apps/windows_preview/yacut_windows_preview.exe）
./build/apps/macos_preview/yacut_macos_preview tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json

# iOS 15+ 模拟器预览 App（或直接打开 proj/iOS/YACut.xcworkspace）
./scripts/ios/build-ios-preview.sh --sim --run

# Android 8.0+ 预览 App（或直接用 Android Studio 打开 proj/Android）
./scripts/android/build-android-preview.sh --run
```

- 桌面预览快捷键 / Desktop preview shortcuts：`Space` 播放/暂停、`S` 停止回开头、`R` 回开头、`E` 后台导出 MP4、`M` 静音、`D` 打印当前渲染计划、`Left/Right` 后退/前进 1s。

---

## 5. 测试、预设、移动端分发与基准测试 / Tests, Presets, Mobile SDK & Benchmarks

### 测试与 SDK 集成 / Tests & SDK Integration
- 运行全套测试 / Run test suite：`ctest --test-dir build --output-on-failure`
- 内置 `CMakePresets.json` 预设：`dev` / `release-agpl` / `release-commercial` / `asan-ubsan` / `tsan` / `fuzz` / `windows-msvc` / `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`
- C++20 接入方通过 `find_package(YACut CONFIG REQUIRED)` 链接 `YACut::yacut`，详见 [docs/delivery_and_release.md](../docs/delivery_and_release.md)。

### iOS & Android 分发构建 / iOS & Android Distribution Builds

```bash
# iOS：打包双切片分发版 YACut.xcframework（详见 proj/iOS/README.md）
./scripts/ios/build-ios-preview.sh --xcframework --release

# Android：打包分发版 :yacut-sdk Release AAR（16 KB 页对齐，详见 proj/Android/README.md）
./scripts/android/build-android-preview.sh --sdk-only --release
```

### 性能基准测试 / Performance Benchmarks

```bash
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_BENCHMARKS=ON -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_DESKTOP_PREVIEW=OFF
cmake --build build/bench --target yacut_benchmark
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal > build/bench/current.json
python3 benchmarks/scripts/compare_bench.py benchmarks/baselines/macos-arm64-m1max-metal.json build/bench/current.json
```
