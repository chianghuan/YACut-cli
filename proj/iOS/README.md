# YACut iOS 工程（`proj/iOS`）

本目录采用标准 **Workspace + SDK Framework + Preview App** 分层结构，最低兼容 **iOS 15.0**（同时支持 iPhone / iPad 模拟器与真机 `arm64`）：

```text
proj/iOS/
├── YACut.xcworkspace/            # 主入口：聚合 YACutSDK + YACutPreview
├── YACutSDK/
│   ├── YACutSDK.xcodeproj        # 动态库 Target: YACut.framework（支持 Swift `import YACut`）
│   ├── YACut.h                   # Umbrella Header
│   ├── YACutVersion.m
│   └── Info.plist
├── YACutPreview/
│   └── YACutPreview.xcodeproj    # 纯 Swift App：以 Link + Embed Frameworks 方式集成 YACut.framework
└── scripts/
    ├── build_yacut_sdk.sh        # YACut.framework Pre-build：增量编译 CMake C++20 引擎
    ├── build_xcframework.sh      # 一键打包分发版 YACut.xcframework（iphoneos + iphonesimulator）
    └── copy_sample_data.sh       # 同步 18 份 720p 示例草稿与素材进 .app/SampleData
```

## 快速开始

```bash
open proj/iOS/YACut.xcworkspace
```

在 Xcode 顶部 Scheme 选择：
- **`YACut`**：单独编译 `YACut.framework`（支持 Simulator / Device / Archive）。
- **`YACutPreview`**：先构建 `YACut.framework`，再将其 Link & Embed 进纯 Swift 的 `YACutPreview.app` 并按 `⌘R` 运行。

## 命令行构建与 XCFramework 打包

```bash
# 1. 仅编译 YACut.framework（模拟器 / 真机）
./scripts/ios/build-ios-preview.sh --framework --sim
./scripts/ios/build-ios-preview.sh --framework --device

# 2. 打包对外分发用 YACut.xcframework（iphoneos + iphonesimulator 双切片）
./scripts/ios/build-ios-preview.sh --xcframework --release
# 输出：build/ios-xcframework/YACut.xcframework

# 3. 编译并启动模拟器 Preview App（以 Framework 方式集成 YACut.framework）
./scripts/ios/build-ios-preview.sh --sim --run

# 4. 编译真机 Preview App（无签名验证 / 指定 Team 签名）
./scripts/ios/build-ios-preview.sh --device
./scripts/ios/build-ios-preview.sh --device --team <YOUR_TEAM_ID>
```
