# YACut SDK & CLI (WIP)

[简体中文](./README.md) · **English**

[![CI](https://github.com/chianghuan/YACut-cli/actions/workflows/ci.yml/badge.svg?branch=master)](https://github.com/chianghuan/YACut-cli/actions/workflows/ci.yml)
![Status](https://img.shields.io/badge/status-pre--1.0%20WIP-orange)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C)
![Platforms](https://img.shields.io/badge/platforms-macOS%20%7C%20Windows%20%7C%20Linux%20%7C%20iOS%2015%2B%20%7C%20Android%208%2B-blue)
[![License](https://img.shields.io/badge/license-AGPLv3%20%2F%20Commercial-informational)](LICENSE)

> [!NOTE]
> **Active Pre-1.0 Development**: The core engine, 5-platform backends, and headless CLI build and run from source today, while SDK APIs and the Draft Schema may still evolve. Prebuilt binaries, Homebrew / Scoop distribution, and the official Agent Plugin are in progress.

### Who Is YACut (Yet-Another Cut) For?

**Developers (YACut SDK) — Build traditional NLEs (like FCP / CapCut), AI-native editing clients, or add local editing capabilities to Agent apps**
- **Full Cross-Platform**: One C++20 engine covering macOS / Windows / Linux / iOS 15+ / Android 8.0+, with unified rendering and playback APIs — no reinventing the wheel
- **Codec & Media Correctness**: Broad container and hardware/software codec support, strictly handling rotation metadata, Edit Lists, VFR A/V sync, and commercial-license-compliant fallbacks
- **Serious Color Management**: Linear premultiplied working space with full support for 10-bit HDR, BT.2390, ACES 2.0 / OCIO v2, and per-asset `.cube` IDT LUTs
- **Scriptable Effects System**: `.yafx` multi-pass GPU shaders + Lua 5.4 pure-function sandbox for declarative transitions, filters, rich-text subtitles, and keyframe animations
- **Performance & Production Reliability**: Zero-readback GPU preview, responsive scrubbing, 60 Hz live parameter hot-reloading, plus lock-screen / background / surface-recreation recovery and resumable background export
- **On-Device AI Session Channel**: Built-in in-process CLI interpreter (`yacut::cli` / `YACutCLI` / `YACutCliSession`), allowing mobile apps to integrate native AI editing without spawning subprocesses

**AI Agents & Creators (YACut CLI) — Plug into desktop AI Agents via Plugins, or embed directly into mobile Agent apps**
- **Agent Plugin & Skill**: Companion MIT-licensed [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin) for out-of-the-box integration with Claude Code / Cursor / Antigravity / Codex / WorkBuddy / Trae / OpenClaw and other major Agent ecosystems
- **Natural-Language Editing**: Pair with your everyday AI Agent to review footage, rough-cut, style fancy titles and subtitles, grade, add transitions, and make surgical adjustments — declarative drafts iterate cleanly without starting over
- **Media-Understanding Toolchain**: Built-in `probe`, contact-sheet frame extraction, audio extraction, and loudness/silence analysis help mainstream multimodal LLMs understand video efficiently while significantly reducing token usage
- **On-Device Mobile Editing**: Run preview and export directly on-device via the SDK's embedded CLI session — avoiding slow cloud uploads, poor offline usability, and fragmented cloud-only editing experiences
- **Pro-Grade Quality & Correctness**: Shares the same rendering engine as native NLE clients, ensuring accurate color management, A/V sync, loudness normalization, and compliant multi-platform delivery — replacing brittle `ffmpeg` command stitching
- **Dynamic On-Demand Effects & Transitions**: Built on the declarative `.yafx` scriptable architecture so AI can tune or dynamically generate arbitrary effects and transitions on demand, breaking free from fixed template libraries

> **Core Docs** *(deep-dive design docs are currently in Chinese)*: [Next Priorities](docs/next_priorities.md) · [Roadmap](docs/roadmap.md) · [Delivery & Release](docs/delivery_and_release.md) · [Lifecycle & Resumable Export](docs/lifecycle_and_recovery_design.md) · [iOS Project & SDK](proj/iOS/README.md) · [Android Project & SDK](proj/Android/README.md) · [Draft v1 Schema Guide](docs/draft_v1_schema_guide.md) · [Subtitles & Fonts](docs/subtitle_and_font_design.md) · [`.yafx` Effect Packages](docs/effect_package_design.md) · [External Algorithm Plugins](docs/external_plugin_design.md) · [Advanced Color Grading](docs/advanced_color_grading_design.md) · [Algorithm & Platform License Matrix](docs/platform_av_algorithm_matrix.md) · [Color Management](docs/color_management.md) · [Format & Compliance Matrix](docs/media_format_support_matrix.md) · [Review Deck Requirements](docs/preview_reviewer_requirements.md) · [Benchmarks](benchmarks/README.md)

---

## Deliverables Summary

### YACut SDK (Embeddable Editing Engine Library)
- **Artifacts**: C++20 `YACut::yacut` · iOS `YACut.framework` / `YACut.xcframework` · Android `:yacut-sdk` AAR (16 KB page-aligned)
- **Editing & Playback**: `YACutEditor` + lifetime-stable `player` / `exporter` / `grabber` control planes, canvas `hit_test` picking, and `YACutPerfMetric` (`render.*` / `audio.*`) telemetry
- **Recovery & Resumable Export**: `suspend` / `resume_player` / `replace_surface` / `trim_memory` lifecycle self-healing; `pause_and_checkpoint` / `start_from_checkpoint` resumable export
- **Embedded AI Channel**: Built-in in-process CLI interpreter (`yacut::cli` / iOS `YACutCLI` / Android `YACutCliSession`)

### YACut CLI (`yacut` Headless Command-Line Tool)
- **Artifacts**: Standalone cross-platform executable `yacut` / `yacut.exe` (macOS / Windows / Linux)
- **Media Inspection**: `probe` for metadata, `inspect-video` for frames & contact sheets, `extract-audio` for ASR-ready audio, `audio analyze` for silence detection & loudness
- **Validation & Diagnostics**: `validate --json` with field-level diagnostics and preset conflict preflight; `presets` / `doctor` environment checks
- **Compliant Export**: `export --json` with 5 workflow presets + 17 platform export presets, 2-pass LUFS loudness normalization, subtitle burn-in/soft-mux, and alpha-channel video export

### YACut Review Deck (Lightweight Reviewer · TODO)
- **Role**: Lightweight live review tool/component paired with AI Agent editing workflows (`--watch` draft hot-reloading) — runs standalone on desktop or embeds directly into desktop/mobile apps (see [docs/preview_reviewer_requirements.md](docs/preview_reviewer_requirements.md))
- **Planned Features**: Frame-accurate stepping and timecode inspection, canvas picking (`hit_test`), timestamped review annotations fed back to Agents for surgical edits, safe-area guides, and A/B comparison

---

## Quickstart

> Prerequisites: **C++20** compiler (Clang 16+ / GCC 13+ / MSVC 19.36+), **CMake >= 3.25**, **Ninja**, and **FFmpeg** dev libraries (optional **OpenColorIO v2** on desktop for ACES 2.0).

### 1. Build from Source (CLI + Desktop Preview)

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build
```

### 2. 30-Second CLI Workflow (Probe → Validate → Export)

```bash
# Inspect media metadata
./build/apps/yacut_cli/yacut probe tests/data/media-720p/BigBuckBunny-720p-av.mp4 --json

# Validate a declarative draft against an export preset
./build/apps/yacut_cli/yacut validate tests/data/drafts/10-preview-video-embedded-audio-720p.json --preset web_compat_h264 --json

# Export offline (streams JSONL progress)
./build/apps/yacut_cli/yacut export tests/data/drafts/10-preview-video-embedded-audio-720p.json -o out.mp4 --preset web_compat_h264 --json
```

### 3. Launch Live Preview (Desktop / iOS / Android)

```bash
# macOS desktop preview (Windows: build/apps/windows_preview/yacut_windows_preview.exe)
./build/apps/macos_preview/yacut_macos_preview tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json

# iOS 15+ Simulator preview app (or open proj/iOS/YACut.xcworkspace in Xcode)
./scripts/ios/build-ios-preview.sh --sim --run

# Android 8.0+ preview app (or open proj/Android in Android Studio)
./scripts/android/build-android-preview.sh --run
```

---

## Development Status

Legend: `✅ Available` · `🚧 In Progress` · `⏳ Planned` (see [Roadmap](docs/roadmap.md) and [Next Priorities](docs/next_priorities.md) for details)

### Platforms & Deliverables

| Platform / Deliverable | Status | Current Coverage |
| :--- | :---: | :--- |
| **macOS** (SDK / CLI / Preview) | ✅ | Metal rendering, hardware codecs, 10-bit HDR preview, desktop preview app |
| **Windows** (SDK / CLI / Preview) | ✅ | Vulkan rendering, hardware decode/encode, HDR preview, desktop preview app |
| **Linux** (SDK / CLI) | ✅ | Vulkan rendering, hardware codecs & headless CPU fallback (physical GPU regression in progress) |
| **iOS 15+** (SDK / Preview App) | ✅ | `YACut.framework` / `xcframework`, Swift/ObjC APIs, embedded AI CLI, lifecycle recovery & resumable export, preview app |
| **Android 8.0+** (SDK / Preview App) | ✅ | Kotlin AAR (16 KB aligned), Vulkan + MediaCodec + AAudio with pure-LGPL fallback, embedded AI CLI, preview app |
| **HarmonyOS NEXT** | ⏳ | Native rendering, audio, and hardware codec backends |
| **Agent Plugin ([`YACut-plugin`](https://github.com/chianghuan/YACut-plugin))** | 🚧 | MIT multi-platform scaffold live; core editing skill authoring and marketplace submissions in progress |
| **Review Deck** | ⏳ | Standalone desktop tool or embeddable app component with `--watch` hot reload, picking, annotations, and A/B compare |
| **Prebuilt Binaries / Homebrew & Scoop** | 🚧 | Cross-platform release packaging and package-manager distribution channels in progress |

### Core Capabilities

| Capability Area | Status | Coverage & Progress |
| :--- | :---: | :--- |
| **Multi-Track Editing & Declarative Drafts** | ✅ | Video/audio/image/GIF/text/subtitle compositing, keyframes & easing curves, speed/reverse, blend modes, canvas picking, JSON Schema validation |
| **Formats, Codecs & Vector Motion** | ✅ | MP4/MOV/MKV/WebM, H.264/HEVC/AV1/VP9/ProRes, auto rotation & Edit List handling, SVG/Lottie vector motion, alpha-channel video export |
| **Color Management & HDR** | ✅ | Linear premultiplied working space, BT.709 / Display P3 / BT.2020 HDR (PQ/HLG), ACES 2.0 / OCIO v2, per-asset `.cube` 3D LUTs |
| **Text & Subtitles** | ✅ | Self-contained commercially compliant font stack, CJK/RTL/BiDi layout, rich-text spans & per-character animators, SRT/WebVTT/ASS burn-in & soft-mux |
| **Scriptable Effects & Transitions (`.yafx`)** | ✅ | Declarative transitions & filters, cross-platform multi-pass GPU shaders + Lua 5.4 sandbox, real-time parameter hot updates |
| **Audio Processing & Analysis** | ✅ | Pitch-preserving time-stretch, 2-pass LUFS normalization, True Peak limiting, streaming silence/loudness/waveform analysis (🚧 Auto Ducking & RF64 in progress) |
| **On-Device Reliability & Resumable Export** | ✅ | End-to-end recovery across lock-screen, backgrounding, surface recreation & GPU resets; lossless segment-checkpoint resumable export with draft/asset fingerprinting |
| **Headless CLI & On-Device AI Session** | ✅ | Probe, contact-sheet extraction, audio extraction/analysis, validation, 5 workflow + 17 platform presets with `--json`; in-process mobile session |
| **Runtime On-Demand Shader Generation** | 🚧 | In-process compilation for AI-generated custom effects/transitions and effect authoring/packaging CLI |
| **Advanced Grading & Visual Intelligence** | 🚧 | Track Matte, Adjustment Layers, speed curves, Compound Clips, curves/levels/Shot Match, Chroma Key, AI matting & motion tracking, STT/TTS |
| **External Algorithm Plugins & Pro Workflows** | ⏳ | Custom/third-party video & audio processor plugins, incremental Undo/Redo editing API, Proxy Media |

---

## Additional Build & CLI Reference

### Tests, Presets & SDK Integration
- Run the test suite: `ctest --test-dir build --output-on-failure`
- Includes 10 `CMakePresets.json` presets (`dev` / `release-agpl` / `release-commercial` / `asan-ubsan` / `tsan` / `fuzz` / `windows-msvc` / `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`). C++20 consumers link via `find_package(YACut CONFIG REQUIRED)` and `YACut::yacut`; see [docs/delivery_and_release.md](docs/delivery_and_release.md).
- Desktop preview shortcuts: `Space` play/pause, `S` stop & rewind, `R` seek to start, `E` background export MP4, `M` mute, `D` dump current render plan, `Left/Right` seek ±1s.

### iOS & Android Distribution Builds

```bash
# iOS: package dual-slice YACut.xcframework (see proj/iOS/README.md)
./scripts/ios/build-ios-preview.sh --xcframework --release

# Android: package distributable :yacut-sdk Release AAR (16 KB aligned; see proj/Android/README.md)
./scripts/android/build-android-preview.sh --sdk-only --release
```

### Common `yacut` CLI Commands

All subcommands support `--json` structured output. Exit codes: `0` success / `1` runtime error / `2` invalid arguments or preset / `3` draft or preflight validation failure.

```bash
# Environment diagnostics and preset listing
./build/apps/yacut_cli/yacut doctor --json
./build/apps/yacut_cli/yacut presets --json

# Generate a contact sheet for multimodal LLM video inspection
./build/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o sheet.jpg --contact-sheet 3x2 --json

# Extract 16 kHz audio (for ASR) and analyze silence/loudness
./build/apps/yacut_cli/yacut extract-audio tests/data/media-720p/BigBuckBunny-720p-av.mp4 -o speech_16k.wav --json
./build/apps/yacut_cli/yacut audio analyze tests/data/media-720p/BigBuckBunny-720p-av.mp4 --silence-db -40 --min-silence-ms 300 --json
```

### Performance Benchmarks

```bash
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_BENCHMARKS=ON -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_DESKTOP_PREVIEW=OFF
cmake --build build/bench --target yacut_benchmark
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal > build/bench/current.json
python3 benchmarks/scripts/compare_bench.py benchmarks/baselines/macos-arm64-m1max-metal.json build/bench/current.json
```

---

## License (Dual License · Provisional)

> **Note**: This project is under active development. The current dual-licensing arrangement reflects interim codec licensing boundaries (GPL/LGPL) and patent compliance considerations, and may evolve as dependency governance matures.

Copyright © 2026 **Jiang Huan**. All rights reserved.

Dual-licensed under **GNU AGPLv3 + Commercial License** (`AGPL-3.0-or-later OR LicenseRef-YACut-Commercial`):

- **Open Source ([`LICENSE`](LICENSE))**: Licensed under **GNU AGPLv3**; development/open-source builds default to `YACUT_ALLOW_GPL_CODECS=ON`.
- **Commercial License ([`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md))**: Required for closed-source desktop/mobile apps or closed-source SaaS deployments. Commercial closed-source distributions must set `-DYACUT_ALLOW_GPL_CODECS=OFF` and dynamically link pure-LGPL FFmpeg (prioritizing native hardware codecs, falling back to `SVT-AV1` / `libvpx` / `OpenH264`).

---

## Feedback & Contact

- **Bug Reports & Feature Requests**: Open an issue on [GitHub Issues](https://github.com/chianghuan/YACut-cli/issues)
- **Contributing**: The architecture is evolving rapidly during Pre-1.0; please open an issue to discuss before submitting large PRs
- **Email**: [jianghuan419@gmail.com](mailto:jianghuan419@gmail.com)
