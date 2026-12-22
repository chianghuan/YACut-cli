# YACut iOS 工程（`proj/iOS`）

本目录采用标准 **Workspace + 模块化 SDK Framework + 纯 Swift Preview App** 分层结构，最低兼容 **iOS 15.0**（同时支持 iPhone / iPad 模拟器与真机 `arm64`）：

```text
proj/iOS/
├── YACut.xcworkspace/                # 主入口：聚合 YACutSDK + YACutPreview
├── YACutSDK/
│   ├── YACutSDK.xcodeproj            # 动态库 Target: YACut.framework（支持 Swift `import YACut`）
│   ├── YACut.h                       # Umbrella Header
│   ├── Public/                       # 对外暴露的原生 ObjC/Swift SDK 接口
│   │   ├── YACutTypes.h              # 错误域/枚举/StageMetric
│   │   ├── YACutMediaProbe.h         # 媒体探测（视频/音频/图片含 HEIC & EXIF）
│   │   ├── YACutEditor.h             # 编辑器总控（草稿/热更/克隆/目标挂载与原位切换）
│   │   ├── YACutPlayer.h             # 控制面 1：实时预览播控与 Scrub
│   │   ├── YACutExporter.h           # 控制面 2：离线交付导出与 Preset 列表
│   │   └── YACutGrabber.h            # 控制面 3：时间线单帧/批量抽帧与网格拼图
│   ├── Sources/                      # Objective-C++ 内部桥接实现
│   └── Info.plist
├── YACutPreview/
│   └── YACutPreview.xcodeproj        # 纯 Swift App：Link + Embed YACut.framework，在 App 层编排 PreviewEngine.swift
└── scripts/
    ├── build_yacut_sdk.sh            # Pre-build：自动按当前平台准备 FFmpeg + 增量编译 CMake C++ 引擎
    ├── build_xcframework.sh          # 一键打包对外分发版 YACut.xcframework（真机 + 模拟器双切片）
    └── copy_sample_data.sh           # Post-build：同步 18 份 720p 示例草稿与素材进 .app/SampleData
```

## 快速开始

```bash
open proj/iOS/YACut.xcworkspace
```

直接选择 `YACutPreview` Scheme 并按 **`⌘R`**：Xcode 会自动准备依赖（首次自动拉取并编译当前平台 LGPL FFmpeg）、增量编译 C++20 引擎、打包 `YACut.framework`，并将其 Link & Embed 进纯 Swift 的 `YACutPreview.app` 运行。

## 命令行构建与 XCFramework 打包

```bash
# 1. 仅编译 YACut.framework（模拟器 / 真机）
./scripts/ios/build-ios-preview.sh --framework --sim
./scripts/ios/build-ios-preview.sh --framework --device

# 2. 打包对外分发用 YACut.xcframework（iphoneos + iphonesimulator 双切片）
./scripts/ios/build-ios-preview.sh --xcframework --release
# 输出：build/ios-xcframework/YACut.xcframework

# 3. 编译并启动模拟器 Preview App
./scripts/ios/build-ios-preview.sh --sim --run

# 4. 编译真机 Preview App（无签名验证 / 指定 Team 签名）
./scripts/ios/build-ios-preview.sh --device
./scripts/ios/build-ios-preview.sh --device --team <YOUR_TEAM_ID>
```
