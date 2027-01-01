# YACut for AI Agents — Install, Build & CLI Reference

> Home: [README (EN)](../README.en.md) · [README (ZH)](../README.md)

---

## 1. Install Companion Agent Plugin (Recommended)

For Agent Skills, editorial guardrails, and the live **YACut Review Deck** across 14 local Agent ecosystems, clone and install [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin):

```bash
git clone https://github.com/chianghuan/YACut-plugin.git
# Follow platform install steps in YACut-plugin/README.md
```

---

## 2. Dependencies & Source Build

Requires a **C++20** compiler (Clang 16+ / GCC 13+ / MSVC 19.36+), **CMake >= 3.25**, **Ninja**, and **FFmpeg** dev libraries (optional **OpenColorIO v2** on desktop for ACES 2.0).

```bash
# macOS (Homebrew)
brew install cmake ninja pkg-config ffmpeg opencolorio

# Ubuntu / Debian
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
  libavformat-dev libavcodec-dev libavutil-dev libswresample-dev libswscale-dev \
  libopencolorio-dev libvulkan-dev glslang-tools libasound2-dev

# Windows: MSVC 19.36+ (VS 2022) + Ninja + CMake + FFmpeg; use the `windows-msvc` preset in CMakePresets.json
```

```bash
# Build CLI + desktop preview
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build

# Verify environment & list export presets
./build/apps/yacut_cli/yacut doctor --json
./build/apps/yacut_cli/yacut presets --json
```

---

## 3. Core `yacut` CLI Commands

All subcommands support `--json`. Exit codes: `0` success, `1` runtime error, `2` bad args/preset, `3` validation failure, `4` cancelled.

```bash
# Inspect media metadata (resolution, fps, rotation, HDR color, audio)
./build/apps/yacut_cli/yacut probe <media> --json

# Extract contact sheet (for visual inspection) & 16 kHz WAV (for ASR)
./build/apps/yacut_cli/yacut inspect-video <media> -o sheet.jpg --contact-sheet 3x2 --json
./build/apps/yacut_cli/yacut extract-audio <media> -o speech_16k.wav --json

# Analyze loudness & silence boundaries
./build/apps/yacut_cli/yacut audio analyze <media> --silence-db -40 --min-silence-ms 300 --json

# Validate & export a declarative draft (JSONL progress)
./build/apps/yacut_cli/yacut validate <draft.json> --resource-root <dir> --preset youtube_1080p_sdr --json
./build/apps/yacut_cli/yacut export <draft.json> --resource-root <dir> -o out.mp4 --preset youtube_1080p_sdr --json

# Launch Web Review Deck server (for YACut-plugin MCP Bridge or browser review)
./build/apps/yacut_cli/yacut preview-server --draft <draft.json> --static-html preview.html --idle-timeout-sec 60
```

- Draft v1 schema & examples: [docs/draft_v1_schema_guide.md](../docs/draft_v1_schema_guide.md) · [`examples/indicator-2026-econ/`](../examples/indicator-2026-econ/)
- In-process SDK CLI session (mobile/desktop): `yacut::cli::CliSession({.working_dir = dir, .sandbox_root = dir, .default_json = true}).run_command(...)`

---

## 4. Native Preview, Tests, Mobile SDK & Benchmarks

```bash
# Run test suite
ctest --test-dir build --output-on-failure

# Native desktop preview (Windows: build/apps/windows_preview/yacut_windows_preview.exe)
./build/apps/macos_preview/yacut_macos_preview <draft.json>

# iOS simulator preview / release XCFramework (see proj/iOS/README.md)
./scripts/ios/build-ios-preview.sh --sim --run
./scripts/ios/build-ios-preview.sh --xcframework --release

# Android preview / release AAR (see proj/Android/README.md)
./scripts/android/build-android-preview.sh --run
./scripts/android/build-android-preview.sh --sdk-only --release

# Performance benchmark
cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DYACUT_BUILD_BENCHMARKS=ON -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_FUZZERS=OFF -DYACUT_BUILD_DESKTOP_PREVIEW=OFF
cmake --build build/bench --target yacut_benchmark
./build/bench/benchmarks/yacut_benchmark --json --profile=macos-arm64-m1max-metal > build/bench/current.json
python3 benchmarks/scripts/compare_bench.py benchmarks/baselines/macos-arm64-m1max-metal.json build/bench/current.json
```

- CMake presets (`CMakePresets.json`): `dev`, `release-agpl`, `release-commercial`, `asan-ubsan`, `tsan`, `fuzz`, `windows-msvc`, `ios-sim-arm64`, `ios-device-arm64`, `android-arm64`.
- C++20 SDK consumers: `find_package(YACut CONFIG REQUIRED)` and link `YACut::yacut` ([docs/delivery_and_release.md](../docs/delivery_and_release.md)).
