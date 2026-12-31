# YACut iOS 工程（`proj/iOS`）

本目录采用标准 **Workspace + 模块化 SDK Framework + 纯 Swift Preview App** 分层结构，最低兼容 **iOS 15.0**（同时支持 iPhone / iPad 模拟器与真机 `arm64`）：

```text
proj/iOS/
├── YACut.xcworkspace/                # 主入口：聚合 YACutSDK + YACutPreview（零告警构建配置）
├── YACutSDK/
│   ├── YACutSDK.xcodeproj            # 动态库 Target: YACut.framework（支持 Swift `import YACut`）
│   ├── YACut.h                       # Umbrella Header
│   ├── Public/                       # 对外暴露的原生 ObjC/Swift SDK 接口
│   │   ├── YACutTypes.h              # 错误域/枚举/挂起级别/运行时事件/PerfMetric
│   │   ├── YACutMediaProbe.h         # 媒体探测（视频/音频/图片含 HEIC & EXIF）
│   │   ├── YACutEditor.h             # 编辑器总控（草稿/热更/克隆/目标挂载与切换/生命周期与内存治理）
│   │   ├── YACutPlayer.h             # 控制面 1：实时预览播控与 Scrub
│   │   ├── YACutExporter.h           # 控制面 2：离线交付导出、Preset 列表与可持久化断点 `YACutExportCheckpoint`
│   │   └── YACutGrabber.h            # 控制面 3：时间线单帧/批量抽帧与网格拼图
│   ├── Sources/                      # Objective-C++ 内部桥接实现
│   └── Info.plist
├── YACutPreview/
│   └── YACutPreview.xcodeproj        # 纯 Swift App：Link + Embed YACut.framework，在 App 层编排 PreviewEngine.swift
└── scripts/
    ├── build_yacut_sdk.sh            # Pre-build：自动按当前平台准备纯 LGPL FFmpeg + 增量编译 CMake C++ 引擎并合并 libYACutSDK.a
    ├── build_xcframework.sh          # 一键打包对外分发版 YACut.xcframework（真机 + 模拟器双切片）
    └── copy_sample_data.sh           # Post-build：同步 21 份 720p 示例草稿、素材与 18 个随包 .yafx 进 .app/SampleData
```

## `YACut.framework` 公共 API 面

`YACut.framework`（动态库，`PRODUCT_MODULE_NAME = YACut`）通过 `YACut.h` 统一导出 6 组公共头文件，支持 Objective-C 与 Swift（`import YACut`）直接调用：

| 模块 / 类型 | 头文件 | 核心能力与关键接口（Swift / ObjC） |
| --- | --- | --- |
| **`YACutTypes`** | `Public/YACutTypes.h` | `YACutErrorDomain`、`YACutErrorCode`（含 `YACutErrorCodeSessionInvalidated` / `YACutErrorCodeSurfaceLost` / `YACutErrorCodeDeviceLost`）、`YACutFillMode`、`YACutWorkingPrecision`、`YACutWorkingColorSpace`、`YACutEditorTarget`、`YACutTransportState`、`YACutScrubAccuracy`、`YACutExportState`（含 `YACutExportStatePaused`）、`YACutSuspendLevel`（`YACutSuspendLevelLight` / `YACutSuspendLevelDeep`）、`YACutRuntimeEventKind`（`YACutRuntimeEventKindSurfaceLost` / `YACutRuntimeEventKindDeviceLost` / `YACutRuntimeEventKindAudioFallbackSilent` / `YACutRuntimeEventKindAudioRecovered` / `YACutRuntimeEventKindExportSuspended`）、`YACutRuntimeEvent`、`YACutRuntimeEventHandler`、`YACutImageEncodeFormat`、`YACutPerfMetric`。 |
| **`YACutEditor`** | `Public/YACutEditor.h` | 编辑器总控（配置 `YACutEditorConfig`、包围盒 `YACutClipBounds`）：草稿加载与热更（`loadDraftJSON(_:)` / `updateParamsPatchJSON(_:)`）、`.yafx` 特效包注册、几何拾取（`hitTest(atMs:normX:normY:)` / `queryLayerBounds(atMs:)`）、计划转储（`dumpPlan()` / `dumpPlan(atMs:)`）、轻量克隆（`cloneEditor()`）、三大控制面挂载/原位切换/释放，以及生命周期与容错接口：<br>• `suspend(with:)`（ObjC：`suspendWithLevel:error:`）：支持 `.light`（停泵/解绑 Surface/裁剪瞬态缓存，保留热解码管线）与 `.deep`（记书签后释放全部编解码与 GPU 池）。<br>• `resumePlayer(with:drawableWidth:drawableHeight:config:resumePlayback:)`（ObjC：`resumePlayerWithMetalLayer:drawableWidth:drawableHeight:config:resumePlayback:error:`）：绑定原/新 `CAMetalLayer`，重建缺失管线并刷新书签首帧。<br>• `replaceSurface(with:drawableWidth:drawableHeight:)`（ObjC：`replaceSurfaceWithMetalLayer:drawableWidth:drawableHeight:error:`）：热替换 `CAMetalLayer`，传 `nil` 安全摘除失效 Surface。<br>• `trimMemory()`（ObjC：`trimMemory`）：非阻塞释放瞬态 GPU/纹理池与缓存，不打断当前附着态。<br>• `setRuntimeEventHandler:`（Swift：`setRuntimeEventHandler(_:)`）：在主队列异步派发 `YACutRuntimeEvent`。 |
| **`YACutPlayer`** | `Public/YACutPlayer.h` | 实时预览控制面（配置 `YACutPlayerConfig`、状态快照 `YACutTransportSnapshot`）：`prepare(atMs:waitReady:)`、`play()` / `pause()` / `stop()` / `seek(toMs:)`、`beginScrub()` / `scrub(toMs:accuracy:)` / `endScrub(atMs:hasFinalPosition:)`、`setLoopEnabled(_:)` / `setVolume(_:)` / `setMuted(_:)`、`setProgressHandler(_:)` 与只读属性 `snapshot` / `active` / `silentAudioFallback`。 |
| **`YACutExporter`** & **`YACutExportCheckpoint`** | `Public/YACutExporter.h` | 离线导出控制面（配置 `YACutExportConfig`、`YACutExportPresetInfo`、`YACutExportSnapshot`）：`YACutExportConfig.availablePresets()`、`start(progressHandler:)`、`cancel()`、`wait()`，以及断点续导接口：<br>• `pauseAndCheckpoint()`（ObjC：`pauseAndCheckpointWithError:`）：在当前帧边界排空编码器、封口已完成分段并释放编解码/GPU 资源，返回可持久化 `YACutExportCheckpoint`（支持 `toJSON()` 与 `YACutExportCheckpoint(fromJSON:)` / `checkpointFromJSON:error:`，含 `schemaVersion`、`outputPath`、`stagingDir`、`draftFingerprint`、`nextVideoFrameIndex`、`totalVideoFrames`、`nextAudioSample`、`audioPcmFrames`、`hasMeasuredLUFS` / `measuredLUFS`、`segmentPaths`、`exportInMs` / `exportOutMs`、`valid`）。<br>• `start(from:progressHandler:)`（ObjC：`startFromCheckpoint:progressHandler:error:`）：从断点异步恢复导出（支持跨 `.deep` 挂起或跨进程重启）。<br>• `YACutExporter.discardCheckpoint(_:)`（ObjC：`+discardCheckpoint:`）：主动放弃断点并清理暂存目录与临时分段（不触碰 `outputPath`）。 |
| **`YACutGrabber`** | `Public/YACutGrabber.h` | 抽帧截图控制面（`YACutGrabberConfig` / `YACutGrabOptions` / `YACutGrabSaveOptions` / `YACutGrabbedFrame`）：同步单帧抓取返回 `UIImage`（`grabFrame(atMs:options:)`）、原子保存 PNG/JPEG/BMP/WebP（`saveFrame(atMs:toPath:options:)`）、N×M 带时间码拼图（`saveContactSheet(toPath:columns:rows:cellWidth:drawTimecode:)`）与异步批量抽帧（`grabBatchAsync(atTimestampsMs:options:onItem:onFinish:)` / `cancelBatch()` / `waitBatch()`）。 |
| **`YACutMediaProbe`** | `Public/YACutMediaProbe.h` | 媒体探测工具（`probeFile(atPath:)` / `probeFileAtPath:error:`），返回 `YACutMediaProbeResult`（含 `YACutVideoStreamInfo` / `YACutAudioStreamInfo` / `YACutSubtitleStreamInfo`），兼容 FFmpeg 音视频与 Apple ImageIO 静态图（含 HEIC 与 EXIF 朝向/SAR 还原）。 |

## `YACutPreview` App 能力概览

`apps/ios_preview/Sources/` 下的纯 SwiftUI 示例 App 直接链接并嵌入 `YACut.framework`，完整演练移动端生产级编排：

- **相册与文件导入 + 导出自动入相册**：通过 `PHPickerViewController`（`DraftPickerSheet.swift`）与 `UIDocumentPickerViewController` 导入系统相册视频/图片或本地 `.json` / 媒体文件，App 层（`PreviewEngine.swift`）借助 `YACutMediaProbe` 自动封装为 v2 草稿；导出面板（`ExportSheet.swift`）支持 5 档交付预设（`web_compat_h264` / `youtube_1080p_sdr` / `tiktok_1080p_vertical` / `mobile_hdr_hlg` / `audio_podcast_m4a`），视频（`.mp4` / `.mov`）导出完成后通过 `PHPhotoLibrary.requestAuthorization(for: .addOnly)` 自动保存至系统相册并支持 `UIActivityViewController` 分享（`Info.plist` 已配置 `NSPhotoLibraryUsageDescription` 与 `NSPhotoLibraryAddUsageDescription`）。
- **草稿 JSON / 渲染计划查看器**：`DraftJsonSheet.swift` 提供分段切换视图，可实时浏览格式化后的草稿 JSON（`currentDraftJson()`）与引擎渲染拓扑转储（`dumpPlan()`），并展示加载告警列表（`warnings`），支持文本选中与一键复制。
- **零回读 Metal 画布与 `AudioQueue` 音频链路**：`MetalCanvasView.swift` 挂载 `CAMetalLayer` 直通 Metal 零回读上屏（iOS 16+ 支持 HDR EDR）与可折叠按节点性能 HUD（`MetricsOverlayView.swift`）；底层音频由 `IosAudioOutput`（`src/yacut/platform/ios/ios_audio_output.mm`）采用 **3×20ms `AudioQueue` 缓冲 + 软膝限幅**（`<= 0.85` 透传、`> 0.85` 平滑 `tanh` 压缩至 `±0.985` 并净化 NaN/Inf、5ms 淡入防爆音）驱动，避免多轨混音削波与欠载破音。
- **后台导出断点续导与低内存治理**：
  - **退后台**：`YACutPreviewApp.swift` 监听 `scenePhase == .background` 与 `UIApplication.didEnterBackgroundNotification`（刻意不在 `.inactive` 阶段阻断，避免相册/权限弹窗丢首帧），预览侧立即阻断 Metal 提交并调用 `suspend(with: .light)`；若存在后台克隆导出（`cloneEditor()`），向系统申请 `UIApplication.shared.beginBackgroundTask(withName: "YACutBackgroundExport")`，在后台时限到期回调或后台内存告警时调用 `pauseAndCheckpoint()` 将断点持久化到 `Caches/YACutResume/pending_export_checkpoint.json`，随后对导出与预览 Editor 执行 `suspend(with: .deep)`。
  - **回前台**：结束后台任务并调用 `resumePlayer(with:..., resumePlayback: false)` 恢复画布首帧（不突兀自动出声），同时自动检测有效断点调用 `start(from:progressHandler:)` 无损续导；若草稿路径或内容已变化，自动调用 `YACutExporter.discardCheckpoint(_:)` 清理过期缓存。
  - **低内存与故障自愈**：响应 `UIApplication.didReceiveMemoryWarningNotification`——前台活跃态对预览与导出 Editor 调用 `trimMemory()` 裁剪瞬态 GPU/纹理池且不打断播放，后台态直接触发 `suspend(with: .deep)`（导出中先落盘断点）；响应 `YACutRuntimeEvent` 在 `.surfaceLost` 时自动 `replaceSurface(...)`，在 `.deviceLost` 时自动 `resumePlayer(...)`。

## 快速开始（零告警 Workspace 构建流）

```bash
open proj/iOS/YACut.xcworkspace
```

直接选择 `YACutPreview` Scheme 并按 **`⌘R`**：
1. `YACutSDK` Pre-build 脚本（`proj/iOS/scripts/build_yacut_sdk.sh`）自动清理 Xcode 注入环境变量防止污染交叉编译探测，首次自动调用 `scripts/ios/build-ffmpeg-ios.sh` 编译当前平台的纯 LGPL 精简版 FFmpeg 7.1.1（`avformat` / `avcodec` / `swresample` / `avutil`，`--disable-gpl --disable-nonfree`）；
2. 增量 CMake 编译 C++20 引擎（`-DYACUT_ALLOW_GPL_CODECS=OFF`，开启 `-Wall -Wextra -Werror` 等严格检查），并通过 `xcrun libtool -static -no_warning_for_no_symbols` 合并生成 `libYACutSDK.a`；
3. Xcode 零告警编译并打包动态库 `YACut.framework`，Link & Embed 进纯 Swift 的 `YACutPreview.app`，最后由 `proj/iOS/scripts/copy_sample_data.sh` 同步 21 份 720p 示例草稿（含 Skia/Lua 矢量、Track Matte、随包 16 特效全景）与随包 `.yafx` 特效后启动运行。

> 更多底层渲染与恢复机制详见 [Apple Metal 设计](../../docs/apple_metal_design.md)、[跨平台硬件加速架构](../../docs/platform_acceleration.md) 与 [生命周期与恢复设计](../../docs/lifecycle_and_recovery_design.md)。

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
