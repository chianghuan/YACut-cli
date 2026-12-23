# YACut HarmonyOS NEXT (OHOS) SDK & Preview Demo (`proj/OHOS`)

This directory provides a standard **HarmonyOS NEXT (API 12+ / Stage Model / Hvigor)** multi-module workspace containing:
- **`yacut-sdk/`** (`@yacut/sdk` HAR library): Node-API (`libyacut_napi.so`) native bridge + ArkTS wrappers for `YACutEditor`, `YACutPlayer`, `YACutExporter`, `YACutGrabber`, `YACutMediaProbe`, and the embedded `YACutCliSession`.
- **`entry/`** (Preview Demo HAP): Minimal ArkTS UI mounting an `XComponent` backed by `yacut::platform::ohos::OhosVideoSurface` (Vulkan `VK_OHOS_surface` zero-readback with automatic `OHNativeWindow` CPU blit fallback), Play/Pause/Seek, offline 720p export, embedded CLI runner, and `UIAbility` foreground/background lifecycle hooks.
- **`scripts/build_ffmpeg_ohos.sh`**: Reproducible cross-compile script for pure-LGPL FFmpeg (`arm64-v8a` / `x86_64`) using the OHOS NDK LLVM toolchain.

```text
proj/OHOS/
├── build-profile.json5               # Multi-module Hvigor project profile (API 12+)
├── hvigorfile.ts                     # Root Hvigor appTasks
├── oh-package.json5                  # Root OHPM manifest
├── hvigor/hvigor-config.json5        # Hvigor execution configuration
├── AppScope/                         # App bundle metadata
├── scripts/build_ffmpeg_ohos.sh      # Pure-LGPL FFmpeg OHOS cross-compile script
├── yacut-sdk/                        # HAR library module (@yacut/sdk)
│   ├── oh-package.json5
│   ├── build-profile.json5           # externalNativeOptions -> CMakeLists.txt
│   ├── hvigorfile.ts
│   └── src/main/
│       ├── module.json5
│       ├── cpp/
│       │   ├── CMakeLists.txt        # Builds libyacut_napi.so linking YACut::yacut + OHOS NDK
│       │   ├── napi_common.{hpp,cpp} # N-API helpers, TsfnCallback, XComponent window registry
│       │   ├── napi_editor.cpp       # Editor / Player / Exporter / Grabber / MediaProbe N-API
│       │   ├── napi_cli.cpp          # Embedded CliSession (sync + async Promise + NDJSON TSFN)
│       │   ├── napi_init.cpp         # RegisterEntryModule + OH_NativeXComponent_Callback
│       │   └── types/libyacut_napi/  # TypeScript declarations (index.d.ts)
│       └── ets/
│           ├── Index.ets             # Public HAR entry point
│           ├── YACutTypes.ets        # Unified enums, errors, configs, snapshots, checkpoints
│           ├── YACutEditor.ets       # YACutEditor / Player / Exporter / Grabber / MediaProbe
│           └── YACutCliSession.ets   # YACutCliSession + YACutCliCancelToken
└── entry/                            # Preview Demo HAP module
    └── src/main/ets/
        ├── entryability/EntryAbility.ets
        └── pages/Index.ets
```

## Prerequisites

- **DevEco Studio**: 5.0+ (HarmonyOS NEXT / API 12+ SDK, Stage Model)
- **OHOS Native SDK (NDK)**: API 12+ (`llvm/bin/clang`, `sysroot/`, `build/cmake/ohos.toolchain.cmake`)
- **CMake**: >= 3.25
- **Shader compiler**: `glslangValidator` (for compiling YACut Vulkan GLSL shaders to SPIR-V)

## 1. Cross-Compile Pure-LGPL FFmpeg for OHOS

Before building in DevEco Studio or via CMake presets, build the LGPL static FFmpeg libraries (`--disable-gpl --disable-nonfree`):

```bash
export OHOS_NDK_HOME="/path/to/openharmony/native"

# Build arm64-v8a (default)
./proj/OHOS/scripts/build_ffmpeg_ohos.sh --abi arm64-v8a

# Or build both arm64-v8a and x86_64
./proj/OHOS/scripts/build_ffmpeg_ohos.sh --abi all

# Optional LGPL/BSD codec libraries (if prebuilt under /path/to/ohos-deps/<abi>):
./proj/OHOS/scripts/build_ffmpeg_ohos.sh --abi arm64-v8a \
  --deps-prefix /path/to/ohos-deps \
  --with-dav1d --with-vpx --with-webp --with-opus
```

Artifacts are installed to `third_party/ffmpeg-ohos/<abi>/` with a generated `lib/cmake/FFMPEG/FFMPEGConfig.cmake`, which `proj/OHOS/yacut-sdk/src/main/cpp/CMakeLists.txt` and CMake presets discover automatically.

## 2. Standalone C++ Core Cross-Build (CMake Presets)

Verify the C++ engine and `yacut::platform_ohos` backends directly from the repository root:

```bash
export OHOS_NDK_HOME="/path/to/openharmony/native"
cmake --preset ohos-arm64
cmake --build --preset ohos-arm64 -j8
```

## 3. DevEco Studio Build & HAR Packaging

1. Open `proj/OHOS` in **DevEco Studio 5.0+**.
2. Sync OHPM dependencies (`ohpm install` in `proj/OHOS`, `yacut-sdk`, and `entry`).
3. **Package `@yacut/sdk` HAR**:
   ```bash
   cd proj/OHOS
   hvigorw assembleHar --mode module -p module=yacut-sdk@default -p product=default --no-daemon
   ```
   The packaged HAR is written to `proj/OHOS/yacut-sdk/build/default/outputs/default/yacut-sdk.har`.
4. **Build Preview Demo HAP**:
   ```bash
   cd proj/OHOS
   hvigorw assembleHap --mode module -p module=entry@default -p product=default --no-daemon
   ```

## 4. ArkTS Quick Start

```ts
import {
  YACutEditor,
  YACutFillMode,
  YACutCliSession,
  YACutSuspendLevel
} from '@yacut/sdk';

// 1. Mount XComponent in ArkTS build():
// XComponent({ id: 'yacut_preview_surface', type: XComponentType.SURFACE, libraryname: 'yacut_napi' })
//   .onLoad(() => { ... })

// 2. Create editor & attach to XComponent surfaceId:
const editor = YACutEditor.create({ resourceRoot: filesDir, preferGpu: true });
editor.load(draftJson);
editor.attachPlayer('yacut_preview_surface', 0, 0, {
  fillMode: YACutFillMode.ASPECT_FIT,
  loop: true
});
editor.player.play();

// 3. Embedded CLI with async NDJSON streaming:
const cli = YACutCliSession.create({ workingDir: filesDir, sandboxRoot: filesDir, defaultJson: true });
const result = await cli.executeAsync('info --json', {
  onStdout: (chunk: string) => console.info(chunk)
});
cli.close();
```

## 5. Device Verification

Install and verify on a HarmonyOS NEXT `arm64-v8a` device via `hdc`:

```bash
# Install signed HAP
hdc install proj/OHOS/entry/build/default/outputs/default/entry-default-signed.hap

# Launch Preview Demo
hdc shell aa start -a EntryAbility -b com.yacut.preview.ohos

# Stream YACut native logs
hdc hilog | grep -E "YACutNAPI|YACutEntryAbility"
```

Verify:
1. Top badge reports `GPU / Vulkan` (or `CPU / Blit` on emulator/fallback devices) and renders the preview frame on the `XComponent` surface.
2. Play / Pause / Seek controls update the playhead smoothly without audio pops or surface UAF.
3. Backgrounding and foregrounding the app triggers `onBackground` (`suspend(LIGHT)`) and `onForeground` (`resumePlayer`) cleanly.
4. Tapping **Export 720p** produces `yacut_demo_export.mp4` in the app sandbox.
5. Running `info --json` in the embedded CLI panel streams JSON output asynchronously without blocking UI interaction.
