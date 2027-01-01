# YACut Android 工程（`proj/Android`）

本目录采用标准 **多模块 Gradle + Kotlin/JNI SDK Library（`:yacut-sdk`）+ 纯 Jetpack Compose Preview App（`:app`）** 分层结构，与 [`proj/iOS`](../iOS) 保持 1:1 概念与能力对称，最低兼容 **Android 8.0（API 26 / `minSdk = 26`）**，目标 **Android 15（API 35 / `compileSdk = 35`）**，主力 ABI 为 **`arm64-v8a`**（16KB 页对齐兼容 Android 15+）：

```text
proj/Android/
├── settings.gradle.kts                   # 主入口：聚合 :yacut-sdk + :app
├── build.gradle.kts                      # 统一基线（AGP 8.7.3 / Kotlin 2.0.21 / Compose 2.0.21 / SDK 35 / NDK 30.0.14904198）
├── gradle.properties                     # 4GB JVM、并行构建与 AndroidX 配置
├── gradlew / gradlew.bat                 # 自包含 Gradle 8.10.2 Wrapper（无需系统预装 Gradle）
├── yacut-sdk/                            # Android Library 模块（产物：yacut-sdk-*.aar）
│   ├── build.gradle.kts                  # 自动确保纯 LGPL FFmpeg + externalNativeBuild 编译 libyacut_jni.so
│   ├── consumer-rules.pro                # ProGuard/R8 JNI 反射保活规则
│   └── src/main/
│       ├── kotlin/com/yacut/sdk/         # 对外暴露的纯 Kotlin SDK 接口（与 proj/iOS/YACutSDK/Public/*.h 1:1 对称）
│       │   ├── YACutTypes.kt             # 错误码/枚举/挂起级别/运行时事件/YACutPerfMetric/YACutExportCheckpoint
│       │   ├── YACutMediaProbe.kt        # 媒体探测与交付预设列表
│       │   ├── YACutEditor.kt            # 编辑器总控（草稿/热更/克隆/Surface 挂载与热替换/生命周期与内存治理）
│       │   ├── YACutPlayer.kt            # 控制面 1：实时预览播控与 Scrub
│       │   ├── YACutExporter.kt          # 控制面 2：离线交付导出与断点续导
│       │   └── YACutGrabber.kt           # 控制面 3：时间线抽帧与网格拼图
│       └── cpp/                          # JNI 桥接层（shared_ptr<EditorState> 防 UAF，零 JNI 引用泄漏）
└── app/                                  # 纯 Kotlin + Jetpack Compose Preview App（仅依赖 project(":yacut-sdk")）
    ├── build.gradle.kts                  # syncSampleData 任务在 preBuild 自动同步 21 份 720p 示例草稿、素材与随包 .yafx 进 APK assets
    └── src/main/
        ├── AndroidManifest.xml           # MainActivity + FileProvider
        ├── res/                          # 深色主题、自适应图标与 FileProvider 路径配置
        └── kotlin/com/yacut/preview/     # PreviewEngine / PreviewViewModel / PreviewScreen / PerfMetricsOverlay / Sheets
```

## 环境前置要求

- **Android Studio**：Ladybug (2024.2) 或更高版本（内置或配置 **JDK 17**）
- **Android SDK**：Platform **35**（`compileSdk = 35`），Build-Tools **35.0.0**
- **Android NDK**：**`30.0.14904198`**（支持 API 26+ `AAudio`、`AMediaCodec`、`ANativeWindow` 与 16KB 页对齐；Skia 预编译产物引用的 libc++ `__hash_memory` 仅在 NDK 30.x 导出，用 28.2 会在链接期报 undefined symbol）
- **CMake**：**`3.31.6`**（已写入 `yacut-sdk/build.gradle.kts` 默认版本，Android Studio 打开后会自动选用或通过 SDK Manager 自动下载；如需覆盖可通过 `-Pyacut.cmakeVersion=...` 指定）
- **着色器编译工具**：`glslangValidator`（用于将内置 Vulkan GLSL 着色器预编译为 SPIR-V）

## 快速开始（Android Studio 一键运行）

1. 在 Android Studio 中选择 **Open** 并打开 `proj/Android` 目录；
2. 确认 `local.properties` 中的 `sdk.dir` 配置正确（Gradle 默认使用 Android SDK 内置 CMake `3.31.6`）；
3. 选择 **`app`** Run Configuration，连接 `arm64-v8a` Android 真机或模拟器并点击 **Run（▶）**：
   - `:yacut-sdk` 在 `preBuild` 阶段自动检查 `third_party/ffmpeg-android/arm64-v8a/`，若不存在则自动调用 `scripts/android/build-ffmpeg-android.sh` 交叉编译纯 LGPL 精简版 FFmpeg 7.1.1（`--disable-gpl --disable-nonfree --enable-pic --enable-static`）；
   - `externalNativeBuild` 增量编译 C++20 引擎（`YACUT_ALLOW_GPL_CODECS=OFF`、`YACUT_ENABLE_VULKAN=ON`）并链接 `libyacut_jni.so`；
   - `:app` 的 `syncSampleData` 任务在 `preBuild` 自动将 `tests/data/` 下 21 份 720p 示例草稿（含 Skia/Lua 矢量、Track Matte、随包 16 特效全景）、素材、字体、字幕与 `assets/effects/` 随包 `.yafx` 特效包打包进 APK `assets/sample_data/`，首次启动自动解压至 `filesDir/sample_data/` 即可离线播放。

## 命令行构建（推荐）

仓库提供一键脚本 `scripts/android/build-android-preview.sh`，自动探测 JDK 17、Android SDK、CMake >= 3.25 与纯 LGPL FFmpeg：

```bash
# 1. 构建 :yacut-sdk AAR 与 :app Debug APK（默认 arm64-v8a）
./scripts/android/build-android-preview.sh

# 2. 构建并直接通过 adb 安装启动到已连接设备/模拟器
./scripts/android/build-android-preview.sh --run

# 3. 仅打包对外分发用 :yacut-sdk AAR（Debug / Release）
./scripts/android/build-android-preview.sh --sdk-only
./scripts/android/build-android-preview.sh --sdk-only --release

# 4. 也可以直接在 proj/Android 下运行自包含 Gradle Wrapper
cd proj/Android
./gradlew :yacut-sdk:assembleDebug :app:assembleDebug
```

产物位置：
- SDK AAR：`proj/Android/yacut-sdk/build/outputs/aar/yacut-sdk-debug.aar`
- Preview APK：`proj/Android/app/build/outputs/apk/debug/app-debug.apk`

独立 C++ 引擎交叉编译验证（CMake Preset）：

```bash
./scripts/android/build-ffmpeg-android.sh --abi arm64-v8a
cmake --preset android-arm64
cmake --build --preset android-arm64 -j8
```

## `:yacut-sdk`（`com.yacut.sdk`）公共 API 速览

`:yacut-sdk` 与 `proj/iOS/YACutSDK/Public/*.h` 保持严格 1:1 概念对齐，所有异步回调（运行时事件、播放进度、导出进度）均自动切换至 Android 主线程 `Looper` 派发，避免重入死锁：

| 模块 / 类型 | 核心能力与关键接口（Kotlin） |
| --- | --- |
| **`YACutTypes`** | `YACutErrorCode`（含 `SESSION_INVALIDATED` / `SURFACE_LOST` / `DEVICE_LOST`）、`YACutException`、`YACutFillMode`、`YACutWorkingPrecision`、`YACutWorkingColorSpace`、`YACutEditorTarget`、`YACutPlayerState`、`YACutScrubAccuracy`、`YACutExportState`（含 `PAUSED`）、`YACutSuspendLevel`（`LIGHT` / `DEEP`）、`YACutRuntimeEventKind` / `YACutRuntimeEvent`、`YACutPerfMetric`、`YACutExportCheckpoint`。 |
| **`YACutEditor`** | `YACutEditor.create(config)`、`load(draftJson)`、`updateParams(patchJson)`、`registerEffectPackage(...)`、`cloneEditor()`、`dumpPlan()`、`hitTest(...)`、`attachPlayer(surface, w, h, config)`、`attachExporter(config)`、`attachGrabber()`、`detachTarget()`、`releaseResources()`、`suspend(level)`、`resumePlayer(surface, w, h, config, resumePlayback)`、`replaceSurface(surface, w, h)`、`resizeSurface(w, h)`、`trimMemory()`、`setRuntimeEventListener(...)`、`setPerfMetricsEnabled(...)`、`pollPerfMetrics()`、`close()`。 |
| **`YACutPlayer`** | `prepare(...)`、`play()`、`pause()`、`stop()`、`seek(ms)`、`beginScrub()`、`scrub(ms, accuracy)`、`endScrub(ms, hasFinalPosition)`、`setLooping(...)`、`setVolume(...)`、`setMuted(...)`、`setProgressListener(...)`、`snapshot`、`isSilentAudioFallback`。 |
| **`YACutExporter`** | `start(onProgress)`、`pauseAndCheckpoint()`、`startFromCheckpoint(checkpoint, onProgress)`、`cancel()`、`waitForCompletion()`、`snapshot`、`YACutExporter.discardCheckpoint(checkpoint)`。 |
| **`YACutGrabber`** | `grabFrame(ptsMs, format, quality, maxWidth, maxHeight)`、`saveFrame(...)`、`saveContactSheet(...)`、`cancelBatch()`、`waitBatch()`。 |
| **`YACutMediaProbe`** | `YACutMediaProbe.sdkVersion`、`YACutMediaProbe.probe(path)`、`YACutMediaProbe.exportPresets()`。 |

### Kotlin SDK 最小集成示例

```kotlin
val editor = YACutEditor.create(
    YACutEditorConfig(
        resourceRoot = draftDir.absolutePath,
        fpsNum = 30,
        fpsDen = 1,
        preferGpu = true,
        enableMetrics = true,
    ),
)
editor.load(draftJson)
editor.attachPlayer(
    surface = surfaceHolder.surface,
    width = surfaceWidth,
    height = surfaceHeight,
    config = YACutPlayerConfig(fillMode = YACutFillMode.ASPECT_FIT, loop = true),
)
editor.player.seek(0.0)
editor.player.play()
```

## 预览 App 能力与 Android 生命周期 / Surface 重建保障

`proj/Android/app`（包名 `com.yacut.preview`）采用纯 Jetpack Compose + Material 3 深色主题，仅调用 `com.yacut.sdk.*`，完整演练生产级移动端治理策略：

- **零回读 Vulkan 画布 + 自动 CPU 回退 + `AAudio` 低延迟音频**：
  - 优先使用 `VK_KHR_android_surface` 零回读上屏，在无 Vulkan 设备/模拟器上自动无感回退至 `ANativeWindow_lock` RGBA8；
  - 视频编解码优先走 NDK `AMediaCodec`（H.264 / HEVC / VP9 / AV1），遇到硬件不支持格式或回收异常（`SESSION_INVALIDATED`）时无缝回退至纯 LGPL FFmpeg 软解；
  - 音频输出采用 API 26+ `AAudio` Float32 + 软膝限幅 + 5ms 淡入防爆音，蓝牙/耳机拔插断连时在独立恢复线程自愈；
  - 右上角支持一键切换 **`PERF HUD (1s p50/p95)`**，针对 `render.present` / `audio.output` 汇点节点展示 `pres X.Xms (buf XXms)` 真实上屏耗时着色。
- **严格的 `SurfaceHolder.Callback` 同步解绑契约（杜绝 `ANativeWindow` UAF）**：
  - `surfaceCreated`：首次记录 Surface 供起播挂载；后台返回或 Surface 重建时自动调用 `resumePlayer(..., resumePlayback = false)` 或 `replaceSurface(...)`，立刻刷新首帧而不突兀出声；
  - `surfaceChanged`：调用 `resizeSurface(w, h)` 更新交换链与视口尺寸；
  - `surfaceDestroyed`：**在回调返回前同步调用** `editor.replaceSurface(null, 0, 0)`，底层 `AndroidVideoSurface` 持有 `submit_mutex` 排空所有在途 GPU/CPU 提交后再释放 `ANativeWindow` 引用。
- **前后台切换、低内存治理与后台导出断点续导**：
  - **`onStop`（退后台）**：普通预览态执行 `suspend(YACutSuspendLevel.LIGHT)` 保留热解码管线；若正在克隆导出（`cloneEditor()`），立即调用 `pauseAndCheckpoint()` 原子持久化断点至 `cacheDir/yacut_resume/pending_export_checkpoint.json` 并对所有 Editor 执行 `suspend(YACutSuspendLevel.DEEP)`；
  - **`onTrimMemory(level)`**：前台内存吃紧（`TRIM_MEMORY_RUNNING_*`）调用 `trimMemory()` 非阻塞裁剪瞬态 GPU/纹理池；`TRIM_MEMORY_UI_HIDDEN` / `TRIM_MEMORY_BACKGROUND` 及以上则保存断点并执行 `suspend(DEEP)`；
  - **`onStart`（回前台）**：恢复画布首帧并自动检测同草稿有效断点，通过 `startFromCheckpoint()` 无损续导；若草稿变更或指纹不匹配，自动调用 `YACutExporter.discardCheckpoint()` 清理残留；
  - **相册导入与导出自动入库**：支持系统 `PickVisualMedia` / `OpenDocument` 导入视频、图片或 JSON 草稿（经 `YACutMediaProbe.probe()` 动态封装）；导出完成的 `.mp4` 自动通过 `MediaStore.Video.Media` 写入系统相册 `Movies/YACut/` 并支持 `FileProvider` 系统分享。

> 更多底层渲染、跨平台硬件加速与生命周期恢复架构详见 [跨平台硬件加速架构](../../docs/platform_acceleration.md) 与 [生命周期与恢复设计](../../docs/lifecycle_and_recovery_design.md)。

## 常见问题排查

1. **`CMake 3.25 or higher is required`**：
   - Android Studio SDK Manager 默认可能只安装了 CMake `3.22.1`。直接运行一次 `./scripts/android/build-android-preview.sh` 即可自动在 `proj/Android/local.properties` 写入 `cmake.dir=<宿主机 CMake 前缀>`，或手动添加该配置后重新 Sync Gradle。
2. **找不到 `glslangValidator`**：
   - macOS 可通过 `brew install glslang` 安装，Linux 可安装 `glslang-tools`；CMake 配置已自动检索常见 Homebrew 路径。
3. **仅构建纯 LGPL 产物核验**：
   - Android 构建全程强制 `YACUT_ALLOW_GPL_CODECS=OFF`，FFmpeg 交叉编译脚本强制 `--disable-gpl --disable-nonfree`，不引入任何 GPL/Non-Free 组件。
