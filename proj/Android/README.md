# YACut Android 工程（`proj/Android`）

本目录预留用于 **YACut Android Preview App（Gradle + NDK CMake + Kotlin / Jetpack Compose）**，与 [`proj/iOS`](../iOS) 保持对称的移动端工程结构。

## 规划结构

```text
proj/Android/
├── settings.gradle.kts
├── build.gradle.kts
├── gradle.properties
└── app/
    ├── build.gradle.kts          # externalNativeBuild -> 根 CMakeLists.txt (arm64-v8a)
    └── src/main/
        ├── AndroidManifest.xml
        ├── cpp/                  # JNI 桥接层（对应 apps/ios_preview/Bridge）
        └── java/com/yacut/preview/  # Kotlin / Compose 预览界面
```

## 依赖的原生后端（待接入）

- `src/yacut/platform/android/`：Vulkan `VK_KHR_android_surface` (`ANativeWindow`) + `AMediaCodec` / `AHardwareBuffer` 零拷贝硬解 + `AAudio` / `Oboe` 低延迟音频输出。
- `scripts/android/build-ffmpeg-android.sh`：NDK 交叉编译纯 LGPL FFmpeg（`arm64-v8a`）。
