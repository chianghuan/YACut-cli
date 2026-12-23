# YACut SDK & CLI (WIP)

[简体中文](./README.md) · **English**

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

## Supported Features

### Engine & Multi-Track Composition
- C++20 coroutine async pipeline, `YACutEditor` (hot-reusable `player` / `exporter` / `grabber` facades with concurrent cloning), hardware master-clock A/V sync, continuous scrub optimization, and end-to-end cancellation.
- Three-tier declarative draft model (Draft v1: L3 assets / L2 tracks / L1 hot parameter updates), JSON Schema 2020-12, and field-level validator.
- Multi-track video, audio, image, animated image, text, and subtitle compositing: position, scale, rotation, anchor, opacity, flip, 4-edge crop, 6 blend modes, generic keyframes & easing curves, speed/reverse playback, thread-safe bounding boxes, and canvas picking (`hit_test`).
- **Cross-Platform Lifecycle & Hardware Resource Recovery (L1–L4)**: Unified `YACutEditor::{suspend, resume_player, replace_surface, trim_memory}` and runtime event callbacks covering L1 silent recovery (hardware decoder / audio / swapchain), L2 live surface replacement, L3 light/deep suspension, and L4 full-stack GPU Device Lost rebuild (implemented on iOS, Android, macOS, Windows, and Linux; see [docs/lifecycle_and_recovery_design.md](docs/lifecycle_and_recovery_design.md)).
- **Segment-Checkpoint Resumable Export**: `YACutExporter::{pause_and_checkpoint, start_from_checkpoint, discard_checkpoint}` with GOP-boundary segment sealing, persisted `ExportCheckpoint` JSON, SHA-256 fingerprinting over canonical serialized draft + external asset metadata, lossless PCM intermediate single-pass AAC concat, and 2-pass LUFS caching (zero overhead on uninterrupted exports).

### Formats, Codecs & Vector Motion
- Containers & video codecs: MP4 / MOV / MKV / WebM / M4A / MP3 / WAV; H.264 / HEVC (8/10-bit) / AV1 / VP9 / VP8 / ProRes (including 4444 Alpha) / MJPEG, etc.; automatic container rotation (Display Matrix) and Edit List correction.
- Still images & vector motion: PNG / JPEG / WebP (with Alpha) / HEIC / AVIF / GIF / APNG / Animated WebP, plus **SVG and Lottie** decoded via bundled MIT-licensed **ThorVG**.
- Alpha-channel video export: ProRes 4444 / 4444 XQ, WebM / MKV VP9 Alpha, macOS HEVC Alpha.

### Color Management & GPU Rendering
- Consistent linear premultiplied-alpha working space across Metal, Vulkan, and CPU (default desktop `RGBA16F`), supporting `BT.709` / `Display P3` / `BT.2020 HDR` (PQ / HLG + BT.2390 tone mapping) and **ACES 2.0** (`aces_cg` + desktop OpenColorIO v2).
- Per-asset IDT `.cube` 3D LUTs, color metadata overrides, headless image ICC v2/v4 parsing, 10-bit HDR monitor passthrough preview (Metal EDR / Vulkan HDR10·scRGB), and `mdcv`/`clli` export metadata.

### Text & Subtitle Engine
- Self-contained commercially compliant typography stack (FreeType + HarfBuzz + SheenBidi + libunibreak + ThorVG COLRv1) with no heavy system-font coupling; supports CJK / RTL / BiDi mixed layouts, strokes, shadows, background boxes, rich-text `spans[]`, and per-character `animators[]`.
- Two-stage rendering: track text renders via `TextRenderOp` (`native_size` + clip-level `x`/`y`/`scale`/`rotation`/`opacity` keyframe animations + Multi-Outlet span-level `.yafx` and whole-clip `.yafx` layering) into any working-space `layer`; subtitle tracks composite in post-ODT display light (203 nits) on Vulkan / Metal / CPU sinks and `YACutGrabber`.
- SRT / WebVTT / ASS / word-level ASR JSON parsing & serialization, static font-license checks, `burn_in` (default) / `soft_mux` / `none` export, and sidecar `.srt` / `.vtt` / `.ass` output (example drafts `tests/data/drafts/23–28`, e.g., [`26-preview-text-yafx-and-subtitle-720p.json`](tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json)).

### Effects & Transitions (`.yafx`)
- Declarative track transitions (`track.transitions[]`, supporting `handle` / `ripple` / `overflow` modes and companion audio crossfades) and per-clip filters (`clip.effects[]`).
- Cross-platform `.yafx` dynamic effect packages: offline SPIR-V / MSL compilation and load-time validation, Lua 5.4.7 pure-function script sandbox, multi-pass declarative GPU graph orchestration, L1 keyframe hot updates, and `bypass`.

### Audio Processing
- Mainstream audio codecs (AAC / MP3 / WAV / FLAC / Opus / ALAC / AC-3, etc.), multi-channel downmixing, and silent fallback on corrupt tracks.
- Pitch-preserving WSOLA time-stretching (`preserve_pitch`), ITU-R BS.1770-4 two-pass loudness normalization (LUFS), 4× True Peak brickwall limiting, and C1 soft limiting.
- Single-pass streaming audio analysis (LUFS / True Peak / waveform peaks / silence segment detection).

### Headless CLI, SDK & Platform Backends
- Standalone `yacut` CLI and SDK-embedded CLI interpreter (`src/yacut/cli/`, iOS `YACutCLI`, Android `YACutCliSession`): `presets`, `doctor`, `--version`, `probe`, `validate`, `inspect-video` (single frame / batch / Contact Sheet / keyframes), `extract-audio`, `audio analyze`, and `export` (unified `--json` / JSONL protocol, 5 workflow presets + 17 export presets, `--subtitles` / `--subtitle-codec` / `--subtitle-sidecar` / `--subtitle-tracks`).
- Desktop & Linux backends: macOS (Metal / VideoToolbox / AudioToolbox / CoreAudio), Windows (Vulkan / D3D11VA / NVENC·QSV·AMF·MF / WASAPI), Linux (Vulkan / NVDEC·VA-API·V4L2 M2M / ALSA·PipeWire), with external-memory zero-copy paths and headless CPU fallback.
- **iOS 15+ Native Backend, Modular SDK & Preview App**: Reuses `platform/apple/` (Metal / VideoToolbox / AudioToolbox / ImageIO) with `platform/ios/` (`CAMetalLayer` presentation and `IosAudioOutput`); ships [`proj/iOS/YACut.xcworkspace`](proj/iOS/README.md), modular ObjC/Swift `YACut.framework` (`import YACut` and dual-slice `YACut.xcframework`), and pure-Swift `YACutPreview` app (lifecycle recovery, `beginBackgroundTask` resumable export, and `render.*`/`audio.*` + `YACutPerfMetric` telemetry).
- **Android 8.0+ Native Backend, Modular Kotlin/JNI SDK & Compose Preview App**: Supports API 26+ (`minSdk=26`, `compileSdk=35`, `arm64-v8a` 16 KB page alignment) via `src/yacut/platform/android/` (`AndroidVideoSurface` zero-readback `VK_KHR_android_surface` Vulkan presentation + `ANativeWindow_lock` CPU fallback, low-latency `AAudioOutput` with disconnect recovery, `MediaCodecVideoDecoder`/`MediaCodecVideoEncoder` with pure-LGPL FFmpeg fallback); ships [`proj/Android/`](proj/Android/README.md) (`:yacut-sdk` Kotlin/JNI AAR + `:app` Jetpack Compose Preview App with lifecycle recovery, resumable export, and `YACutPerfMetric` HUD), backed by `scripts/android/build-ffmpeg-android.sh` for automated pure-LGPL FFmpeg 7.1.1 cross-compilation (`YACUT_ALLOW_GPL_CODECS=OFF`).
- Desktop preview apps (`macos_preview` / `windows_preview`), single-target C++20 SDK (`YACut::yacut`), 10 CMake Presets (including `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`), Sanitizers / Fuzz / `clang-tidy-diff` / `jscpd` quality gates, and benchmark suite.

---

## In Development

### Creative Capabilities & Visual Intelligence
- Advanced text template packages (animated backdrops + Lua orchestration).
- Track Matte, Adjustment Layers, speed curves (`speed_curve`), and Compound Clips.
- 360° panoramic Reframe virtual camera and expanded `.yafx` transition/filter asset library.
- Advanced color & histogram grading ([design](docs/advanced_color_grading_design.md)): levels/curves, reference-frame Shot Match, keyframed & 2-pass anti-flicker dynamic histogram grading, local contrast / dehaze (CLAHE).
- Chroma Key (green/blue screen keying, despill, edge feathering, garbage matte), AI smart matting, and motion tracking (point / planar tracking).

### AI Toolchain & Review Experience
- AI effect authoring CLI (`yacut-effect`: compile check / headless preview / one-command `.yafx` packaging) & in-process runtime shader compilation.
- Speech-to-Text (word-level STT timestamps) and Text-to-Speech (TTS).
- Lightweight hot-reloading **Review Deck** (`--watch` hot reload, frame stepping, canvas picking, timecode annotations, safe areas, and A/B comparison).

### Audio & Container Enhancements
- Automatic music ducking (Audio Ducking), SIMD / `vDSP` hot-path mixing acceleration, and standalone audio processing CLI.
- RF64 support for >4 GB WAV files.

### Cross-Platform & Advanced Engineering
- External A/V algorithm plugin pipeline ([design](docs/external_plugin_design.md)): inject third-party/custom video & audio processors via `BackendRegistry` into `RenderPlan` / `AudioPipeline` scheduling, cancellation, and latency compensation (enabling AI matting, denoising, stem separation, and mastering).
- HarmonyOS NEXT native backend (rendering, audio, hardware codecs), advanced Android zero-copy (`AHardwareBuffer` external textures / `AImageDecoder`), and lightweight mobile camera Log / RRT·ODT without OCIO.
- Linux physical GPU hardware regression, Windows physical HDR display verification, and extreme dirty-VFR hardening.
- Incremental editing command API with Undo/Redo and Proxy Media workflow.

---

## Build & Usage

### Dependencies
- **C++20** compiler (GCC 13+ / Clang 16+ / MSVC 19.36+)
- **CMake >= 3.25**, **Ninja**
- **FFmpeg** development libraries
- **OpenColorIO v2** (optional, BSD-3; automatically enables ACES 2.0 on desktop when `YACUT_ENABLE_OCIO=ON`, strictly enforced by release presets)

### Build & Test

```bash
cmake -S . -B build/preview -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build/preview
ctest --test-dir build/preview --output-on-failure
```

Supports `CMakePresets.json` (10 presets: `dev` / `release-agpl` / `release-commercial` / `asan-ubsan` / `tsan` / `fuzz` / `windows-msvc` / `ios-sim-arm64` / `ios-device-arm64` / `android-arm64`) and single-target C++20 SDK consumption (`find_package(YACut CONFIG REQUIRED)` linking `YACut::yacut`); see [docs/delivery_and_release.md](docs/delivery_and_release.md).

### Desktop Preview

```bash
# macOS
./build/preview/apps/macos_preview/yacut_macos_preview tests/data/drafts/17-preview-yafx-burn-wipe-720p.json

# Windows
./build/preview/apps/windows_preview/yacut_windows_preview.exe tests/data/drafts/17-preview-yafx-burn-wipe-720p.json
```

Shortcuts: `Space` play/pause, `S` stop & rewind, `R` seek to start, `E` background export MP4, `M` mute, `D` dump current `RenderPlan`, `Left/Right` seek ±1s.

### iOS 15+ SDK & Preview App

```bash
# Open in Xcode (select YACutPreview scheme and press ⌘R)
open proj/iOS/YACut.xcworkspace

# Build and launch YACutPreview in the iOS Simulator via CLI
./scripts/ios/build-ios-preview.sh --sim --run

# Package dual-slice distributable YACut.xcframework (build/ios-xcframework/YACut.xcframework)
./scripts/ios/build-ios-preview.sh --xcframework --release
```

See [proj/iOS/README.md](proj/iOS/README.md) for details.

### Android 8.0+ SDK & Preview App

```bash
# Open proj/Android directly in Android Studio (uses SDK CMake 3.31.6 and NDK 28.2.13676358)

# One-command build for :yacut-sdk AAR and :app Debug APK (auto cross-compiles pure-LGPL FFmpeg)
./scripts/android/build-android-preview.sh

# Build, install via adb, and launch on a connected device/emulator
./scripts/android/build-android-preview.sh --run

# Package distributable :yacut-sdk Release AAR only (arm64-v8a, 16 KB page-aligned)
./scripts/android/build-android-preview.sh --sdk-only --release

# Standalone verification of C++20 core Android cross-compilation (CMake Preset)
./scripts/android/build-ffmpeg-android.sh --abi arm64-v8a
cmake --preset android-arm64 && cmake --build --preset android-arm64
```

See [proj/Android/README.md](proj/Android/README.md) for details.

### `yacut` Headless CLI

All subcommands support `--json` structured output. Exit codes: `0` success / `1` runtime error / `2` invalid arguments or preset / `3` draft or preflight validation failure.

```bash
# Inspect presets and run environment diagnostics
./build/host/apps/yacut_cli/yacut presets --json
./build/host/apps/yacut_cli/yacut doctor --json

# Probe metadata and extract a contact sheet
./build/host/apps/yacut_cli/yacut probe tests/data/media-720p/BigBuckBunny-720p-av.mp4 --json
./build/host/apps/yacut_cli/yacut inspect-video tests/data/media-720p/BigBuckBunny-720p.mp4 -o sheet.jpg --contact-sheet 3x2 --json

# Extract audio and analyze (LUFS / True Peak / silence segments / waveform)
./build/host/apps/yacut_cli/yacut extract-audio tests/data/media-720p/BigBuckBunny-720p-av.mp4 -o speech_16k.wav --json
./build/host/apps/yacut_cli/yacut audio analyze tests/data/media-720p/BigBuckBunny-720p-av.mp4 --silence-db -40 --min-silence-ms 300 --json

# Validate a draft and export offline (--json streams JSONL progress)
./build/host/apps/yacut_cli/yacut validate tests/data/drafts/10-preview-video-embedded-audio-720p.json --preset web_compat_h264 --json
./build/host/apps/yacut_cli/yacut export tests/data/drafts/10-preview-video-embedded-audio-720p.json -o out.mp4 --preset web_compat_h264 --json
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
