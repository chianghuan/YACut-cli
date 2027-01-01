# YACut for AI Agents — Install & Build Guide

> Home: [README (EN)](../README.en.md) · [README (ZH)](../README.md)

---

## 1. Install Dependencies & Build `yacut` CLI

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
# Configure & build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYACUT_BUILD_DESKTOP_PREVIEW=ON
cmake --build build

# Verify installation (add build/apps/yacut_cli to PATH if desired)
./build/apps/yacut_cli/yacut doctor --json
```

---

## 2. Install Companion Agent Plugin (`YACut-plugin`)

Clone and install [`YACut-plugin`](https://github.com/chianghuan/YACut-plugin) for your host Agent (14 local ecosystems supported). It bundles the complete `yacut-editor` Skill (all CLI subcommands, Draft v1 workflow, editorial craft guardrails, and the live **YACut Review Deck**):

```bash
git clone https://github.com/chianghuan/YACut-plugin.git
# Follow the host-specific install steps in YACut-plugin/README.md
```

- Quick reference without the plugin: run `yacut --help` and see [docs/draft_v1_schema_guide.md](../docs/draft_v1_schema_guide.md) · [`examples/indicator-2026-econ/`](../examples/indicator-2026-econ/).

---

## 3. Optional: Tests, Native Preview, Mobile SDK & Benchmarks

```bash
# Test suite
ctest --test-dir build --output-on-failure

# Native desktop preview (Windows: build/apps/windows_preview/yacut_windows_preview.exe)
./build/apps/macos_preview/yacut_macos_preview <draft.json>

# iOS simulator preview / release XCFramework (proj/iOS/README.md)
./scripts/ios/build-ios-preview.sh --sim --run
./scripts/ios/build-ios-preview.sh --xcframework --release

# Android preview / release AAR (proj/Android/README.md)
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
- C++20 SDK consumers: `find_package(YACut CONFIG REQUIRED)` and link `YACut::yacut` ([docs/delivery_and_release.md](../docs/delivery_and_release.md)); in-process CLI via `yacut::cli::CliSession`.
