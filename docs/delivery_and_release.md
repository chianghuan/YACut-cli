# YACut.CLI 交付与发布工程指南（Delivery & Release Engineering）

本文档面向研发、CI/CD 维护者与发行负责人，系统说明 **YACut.CLI** 从开发环境初始化、标准化构建、动态依赖收敛、开源许可合规门禁、离线干净 PATH 冒烟验收，到终端安装部署与 GitHub Actions 自动化发版的完整工程链路。

---

## 1. 交付物形态与目录结构

YACut.CLI 提供**跨平台桌面/Linux 独立绿色包（Standalone Bundle）**、**无头 Linux Docker 镜像**、**iOS 15+ 模块化 SDK（`YACut.framework` / `YACut.xcframework`）与 `YACutPreview` App** 以及 **Android 8.0+ 模块化 Kotlin/JNI SDK（`yacut-sdk-*.aar`）与 Jetpack Compose Preview App（`app-*.apk`）** 四种标准交付形态。桌面/Linux 独立包均不要求目标机器预装 MSYS2、Homebrew、FFmpeg、OpenColorIO 或 Vulkan SDK。

### 1.1 独立绿色包命名规范

由 `scripts/package/package-release.py` 生成单顶层目录压缩包与统一校验文件：

| 平台 | 架构 | 归档文件名示例 | 校验文件 |
| --- | --- | --- | --- |
| Windows | `x64` | `yacut-<ver>-windows-x64-agpl.zip` / `...-commercial.zip` | `SHA256SUMS.txt` |
| macOS | `arm64` / `x64` | `yacut-<ver>-macos-arm64-agpl.tar.gz` / `...-commercial.tar.gz` | `SHA256SUMS.txt` |
| Linux | `x64` / `arm64` | `yacut-<ver>-linux-x64-agpl.tar.gz` / `...-commercial.tar.gz` | `SHA256SUMS.txt` |

### 1.2 解压后的标准目录布局

```text
yacut-<ver>-<os>-<arch>-<flavor>/
├── bin/
│   ├── yacut(.exe)              # 主命令行可执行文件
│   ├── yacut.dll                # （仅 Windows，YACUT_BUILD_SHARED=ON）C++20 SDK 动态库
│   └── *.dll                    # （仅 Windows）收敛后的非系统运行时 DLL（含 FFmpeg / OCIO / MinGW 运行时）
├── include/
│   └── yacut/                   # C++20 SDK 公开头文件（含构建期生成的 yacut/config.hpp）
├── lib/
│   ├── libyacut.* / yacut.lib   # C++20 SDK 动态/静态库及导入库
│   ├── cmake/YACut/             # find_package(YACut CONFIG REQUIRED) CMake 配置文件
│   └── *.dylib / *.so*          # （仅 macOS / Linux）收敛后的非系统动态库（已重写相对 RPATH）
├── symbols/                     # （可选）分离的调试符号（.pdb / .dSYM / .debug）
└── share/
    └── yacut/
        ├── licenses/
        │   ├── LICENSE                  # AGPL-3.0-or-later 主许可
        │   ├── LICENSE-COMMERCIAL.md    # 商业授权说明
        │   └── THIRD_PARTY_NOTICES.txt  # 自动汇总的第三方开源声明
        └── schema/
            └── draft.v1.schema.json     # Draft v1 JSON Schema
```

- **Windows**：遵循 Windows Loader 同目录搜索规则，所有非系统依赖 DLL 与 `yacut.exe` 同置于 `bin/`，避免污染系统目录或依赖宿主机 `PATH`。
- **macOS**：动态库收敛至 `lib/`，二进制与 dylib 内部路径通过 `install_name_tool` 改写为 `@executable_path/../lib/<name>` 并完成 ad-hoc `codesign -f -s -`。
- **Linux**：动态库收敛至 `lib/`，CMake `INSTALL_RPATH` 与 `patchelf` 统一设置 `$ORIGIN/../lib`，无需外部 `LD_LIBRARY_PATH`。
- **Docker 镜像**：基于 `ubuntu:24.04` 多阶段构建（`Dockerfile`），运行阶段将独立包安装至 `/opt/yacut`，设置 `ENTRYPOINT ["/opt/yacut/bin/yacut"]`，镜像内零编译工具链残留。

### 1.3 iOS 15+ SDK 与预览工程交付（`proj/iOS`）

面向 Apple 移动端（最低兼容 **iOS 15.0**，`arm64` 真机 + 模拟器），仓库提供模块化 ObjC/Swift 动态库与纯 Swift 预览 App（详见 [proj/iOS/README.md](../proj/iOS/README.md)）：

- **Xcode 主入口**：`proj/iOS/YACut.xcworkspace`，聚合 `proj/iOS/YACutSDK/YACutSDK.xcodeproj`（动态库 Target `YACut.framework`，支持 Swift `import YACut`）与 `proj/iOS/YACutPreview/YACutPreview.xcodeproj`（纯 Swift `YACutPreview.app`，Link + Embed `YACut.framework`）。
- **Pre-build 自动依赖与引擎编译**：`proj/iOS/scripts/build_yacut_sdk.sh` 按当前 `PLATFORM_NAME`（`iphonesimulator` / `iphoneos`）自动按需调用 `scripts/ios/build-ffmpeg-ios.sh` 准备纯 LGPL FFmpeg，并以 `-DYACUT_ALLOW_GPL_CODECS=OFF -DYACUT_ENABLE_OCIO=OFF` 增量编译并合并单文件静态核心 `libYACutSDK.a` 供 `YACut.framework` 链接。
- **双切片 XCFramework 打包**：`proj/iOS/scripts/build_xcframework.sh` 一键归档 `iphoneos arm64` + `iphonesimulator arm64`（开启 `BUILD_LIBRARY_FOR_DISTRIBUTION=YES`），输出 `build/ios-xcframework/YACut.xcframework`。
- **统一命令行构建入口（`scripts/ios/build-ios-preview.sh`）**：
  ```bash
  # 仅编译 YACut.framework（模拟器 / 真机）
  ./scripts/ios/build-ios-preview.sh --framework --sim
  ./scripts/ios/build-ios-preview.sh --framework --device

  # 打包对外分发用双切片 YACut.xcframework（Release）
  ./scripts/ios/build-ios-preview.sh --xcframework --release

  # 编译并启动模拟器 YACutPreview.app / 编译真机包
  ./scripts/ios/build-ios-preview.sh --sim --run
  ./scripts/ios/build-ios-preview.sh --device                 # 无签名构建验证
  ./scripts/ios/build-ios-preview.sh --device --team <TEAM_ID>
  ```

### 1.4 Android 8.0+ SDK 与预览工程交付（`proj/Android`）

面向 Android 移动端（最低兼容 **Android 8.0 / API 26**，`minSdk = 26`，`compileSdk = 35`，主力 ABI 为 **`arm64-v8a`**，链接 `libyacut_jni.so` 与静态 FFmpeg 均开启 `-Wl,-z,max-page-size=16384` **16KB ELF 页对齐**以兼容 Android 15+），仓库提供模块化 Kotlin/JNI AAR 与纯 Jetpack Compose 预览 App（详见 [proj/Android/README.md](../proj/Android/README.md)）：

- **Gradle 主入口与工具链基线**：`proj/Android/settings.gradle.kts` 聚合 `:yacut-sdk`（输出 `proj/Android/yacut-sdk/build/outputs/aar/yacut-sdk-*.aar`，封装 `com.yacut.sdk.*` Kotlin API、`libyacut_jni.so` 与 `consumer-rules.pro` R8 保活规则，含 `render.*`/`audio.*` 与 `YACutPerfMetric` 性能监控）与 `:app`（输出 `proj/Android/app/build/outputs/apk/{debug,release}/app-*.apk`，仅依赖 `project(":yacut-sdk")`）。默认工具链基线为 Gradle `8.10.2` Wrapper、AGP `8.7.3`、Kotlin `2.0.21`、NDK **`28.2.13676358`** 与 Android Studio 默认 CMake **`3.31.6`**（写入 `proj/Android/yacut-sdk/build.gradle.kts`，可通过 `-Pyacut.cmakeVersion=...` 覆盖）。
- **Pre-build 自动纯 LGPL FFmpeg 交叉编译**：`:yacut-sdk` 的 `ensureFfmpegAndroid` 任务（绑定 `preBuild`）按目标 ABI 检查 `third_party/ffmpeg-android/<abi>/lib/libavcodec.a`，缺失时自动调用 `scripts/android/build-ffmpeg-android.sh` 交叉编译纯 LGPL 精简版 FFmpeg 7.1.1（`--disable-gpl --disable-nonfree --enable-pic --enable-static`）；`externalNativeBuild` 强制开启 `-DYACUT_ALLOW_GPL_CODECS=OFF -DYACUT_ENABLE_OCIO=OFF -DYACUT_ENABLE_VULKAN=ON -DYACUT_WARNINGS_AS_ERRORS=ON`。
- **统一命令行构建入口（`scripts/android/build-android-preview.sh`）**：
  ```bash
  # 构建 :yacut-sdk Debug AAR 与 :app Debug APK（默认 arm64-v8a）
  ./scripts/android/build-android-preview.sh

  # 仅打包对外分发用 :yacut-sdk AAR（Debug / Release）
  ./scripts/android/build-android-preview.sh --sdk-only
  ./scripts/android/build-android-preview.sh --sdk-only --release

  # 构建并通过 adb 安装启动到已连接真机/模拟器
  ./scripts/android/build-android-preview.sh --run

  # 独立验证 C++20 核心 Android 交叉编译（CMake Preset）
  ./scripts/android/build-ffmpeg-android.sh --abi arm64-v8a
  cmake --preset android-arm64 && cmake --build --preset android-arm64
  ```

---

## 2. 一次性构建环境初始化

所有环境脚本位于 `scripts/env/`，均支持幂等重跑与 `--dry-run` / `-DryRun` 预演，并在结束时自动执行 `check-env.py` 预检。

### 2.1 各平台初始化命令

- **Windows（MSYS2 UCRT64 / MSVC，PowerShell 5.1+）**
  ```powershell
  # 预览将执行的安装步骤
  .\scripts\env\setup-dev-windows.ps1 -DryRun

  # 执行完整环境初始化（安装 UCRT64 工具链、CMake、Ninja、FFmpeg、Vulkan Headers、glslang、OpenColorIO）
  .\scripts\env\setup-dev-windows.ps1

  # 若使用本地 MSVC（/W4 /WX）构建，先激活 MSVC 工具链环境再使用 windows-msvc 预设
  . .\scripts\env\activate-msvc.ps1
  cmake --preset windows-msvc
  ```
- **macOS（Homebrew）**
  ```bash
  ./scripts/env/setup-dev-macos.sh --dry-run
  ./scripts/env/setup-dev-macos.sh
  ```
- **Linux（Ubuntu/Debian `apt` 或 Fedora/RHEL `dnf`）**
  ```bash
  ./scripts/env/setup-dev-linux.sh --dry-run
  ./scripts/env/setup-dev-linux.sh
  ```

### 2.2 构建前环境预检（`scripts/env/check-env.py`）

纯 Python 3 标准库实现（零 `pip` 依赖），校验并表格化输出当前主机工具链状态：

```bash
python scripts/env/check-env.py
# 或输出机器可读 JSON（供 CI / 诊断脚本消费）
python scripts/env/check-env.py --json
```

检查项包括：
- 操作系统与 CPU 架构、Python 3、Git
- **CMake >= 3.25**、**Ninja**、C++20 编译器（`g++` / `clang++` / `cl`）、`pkg-config`
- **FFmpeg 开发库**（`libavformat >= 59`、`libavcodec >= 59`、`libavutil >= 57`、`libswresample >= 4`），并通过 `ffmpeg -buildconf` 自动识别当前 FFmpeg 为 GPL 或 LGPL 构建
- **OpenColorIO v2**（可选，BSD-3）与 **Vulkan Headers / SDK**（仅需头文件，无需强依赖系统 Vulkan 运行时库）

关键必选工具缺失时返回非零退出码，第一时间阻断无效构建。

---

## 3. 标准化构建（`CMakePresets.json` 与 `build.py`）

项目采用 **CMakePresets.json (version 6)** 统一管理配置、构建与测试预设，并由 `scripts/build/build.py` 作为跨平台构建入口。

### 3.1 预设矩阵（10 档 Preset，覆盖 AGPL / Commercial / Sanitizers / Fuzz / MSVC / iOS / Android）

| Preset 名称 | 输出目录 | `CMAKE_BUILD_TYPE` | `YACUT_BUILD_TESTS` | `YACUT_ALLOW_GPL_CODECS` | 许可形态与用途 |
| --- | --- | --- | --- | --- | --- |
| `dev` | `build/dev` | `RelWithDebInfo` | `ON` | `ON` | 日常开发与 CI 回归（含全量单元测试） |
| `release-agpl` | `build/release-agpl` | `Release` | `OFF` | `ON` | 开源 AGPL 发版（`YACUT_RELEASE_ASSERT_OCIO=ON`，允许 `libx264`/`libx265` 等 GPL 软编） |
| `release-commercial` | `build/release-commercial` | `Release` | `OFF` | `OFF` | 商业闭源发版（`YACUT_RELEASE_ASSERT_OCIO=ON`，禁用 GPL 软编，仅允许 LGPL / 平台原生硬编） |
| `asan-ubsan` | `build/asan-ubsan` | `RelWithDebInfo` | `ON` | `ON` | ASan + UBSan + LSan 内存与未定义行为回归（配合 `tests/lsan.supp`） |
| `tsan` | `build/tsan` | `RelWithDebInfo` | `ON` | `ON` | ThreadSanitizer 并发数据竞争检测（配合 `tests/tsan.supp`） |
| `fuzz` | `build/fuzz` | `RelWithDebInfo` | `OFF` | `ON` | LibFuzzer 模糊测试（开启 `YACUT_BUILD_FUZZERS=ON`，构建 6 个 Fuzz 目标） |
| `windows-msvc` | `build/windows-msvc` | `RelWithDebInfo` | `ON` | `OFF` | Windows MSVC `/W4 /WX` 零警告与商用动态 SDK 集成验证（配合 `scripts/env/activate-msvc.ps1`） |
| `ios-sim-arm64` | `build/ios-sim-arm64` | `RelWithDebInfo` | `OFF` | `OFF` | macOS 交叉编译 iOS 15+ 模拟器静态 SDK（`arm64`，`YACUT_ENABLE_OCIO=OFF`） |
| `ios-device-arm64` | `build/ios-device-arm64` | `Release` | `OFF` | `OFF` | macOS 交叉编译 iOS 15+ 真机静态 SDK（`arm64`，`YACUT_ENABLE_OCIO=OFF`） |
| `android-arm64` | `build/android-arm64` | `RelWithDebInfo` | `OFF` | `OFF` | Android NDK 交叉编译 Android 8.0+ 静态 SDK（`arm64-v8a` / `android-26`，纯 LGPL FFmpeg + Vulkan，`YACUT_ENABLE_OCIO=OFF`） |

> **注意**：`CMakePresets.json` 与原有手工目录（如 `build/host`）互不冲突，可并行共存。

### 3.2 统一构建驱动（`scripts/build/build.py`）

```bash
# 本地开发构建并自动运行 ctest
python scripts/build/build.py --preset dev

# 开源 AGPL 发版构建
python scripts/build/build.py --preset release-agpl

# 商业 Commercial 发版构建
python scripts/build/build.py --preset release-commercial

# 常用扩展参数
python scripts/build/build.py --preset dev --clean --jobs 16
python scripts/build/build.py --preset dev --skip-tests
python scripts/build/build.py --build-dir build/host --dry-run
```

### 3.3 构建元数据与自检命令

`cmake/Version.cmake` 在配置阶段生成 `${CMAKE_BINARY_DIR}/generated/yacut/config.hpp`（统一导出特性开关与许可风味单一事实源：`YACUT_HAS_OCIO` / `YACUT_HAS_VULKAN` / `YACUT_HAS_METAL` / `YACUT_ALLOW_GPL_CODECS` 等），同时配合 `cmake/UpdateBuildInfo.cmake` 在构建期按需刷新 `${CMAKE_BINARY_DIR}/generated/yacut_build_info.hpp`（采集 Git 短 SHA、无 Git 回落 `"unknown"` 及 UTC 构建时间戳）。

编译产物自带以下运维诊断能力：

```bash
# 查看版本与构建元数据（支持人类可读与 JSON 格式）
yacut --version
yacut --version --json

# 运行时能力体检（查询 BackendRegistry：可用编解码器、GPU/渲染后端、OCIO 状态）
yacut doctor
yacut doctor --json
```

---

## 4. 打包、依赖收敛与合规门禁

发版交付阶段依次执行**依赖收敛 → 许可门禁 → 离线冒烟 → 归档与校验和生成**四个严格关卡。

### 4.1 Vulkan 动态加载解耦（零静态导入表依赖）

为确保 `yacut.exe`（Windows）与 `yacut`（Linux）在**未安装显卡驱动或无 Vulkan 运行时的无头服务器/云主机**上仍能正常启动并平滑回落 CPU 管线：

- 编译期仅引入 Vulkan 头文件并开启 `VK_NO_PROTOTYPES`，不再静态/导入链接 `Vulkan::Vulkan`（`vulkan-1.dll` / `libvulkan.so.1`）。
- 运行期由 `src/yacut/platform/vulkan/vulkan_loader.{hpp,cpp}` 通过 `LoadLibraryA("vulkan-1.dll")`（Windows）或 `dlopen("libvulkan.so.1" | "libvulkan.so", RTLD_NOW | RTLD_LOCAL)`（Linux）按需加载并解析 `vkGetInstanceProcAddr` 及全部 Vulkan 函数指针。
- 若系统缺失 Vulkan 运行时，Vulkan 探测与上下文初始化将优雅返回不可用，`yacut --help`、`yacut doctor` 及 `yacut export --cpu` 等流程不受任何影响。
- 验证方式（Windows）：`objdump -p build/host/apps/yacut_cli/yacut.exe | Select-String "DLL Name:"` 中不应出现 `vulkan-1.dll`。

### 4.2 独立打包与依赖收敛（`scripts/package/bundle.py`）

```bash
python scripts/package/bundle.py \
  --build-dir build/release-agpl \
  --output-dir build/dist \
  --flavor agpl
```

执行流程：
1. 调用 `cmake --install <build-dir> --prefix <output-dir>`（基于 `cmake/Packaging.cmake` 与 `src/yacut/CMakeLists.txt` 的 `FILE_SET HEADERS` 安装可执行文件、完整的 C++20 SDK 公开传递头文件闭环与 `YACutConfig.cmake`、许可文件及 Draft v1 Schema；若目标未配置 install 规则则自动回落复制 `yacut(.exe)`）。
2. 递归解析并收敛非系统动态库：
   - **Windows**：从 `bin/yacut.exe` 递归解析 `objdump -p` 的 `DLL Name:`，跳过操作系统核心 DLL（`kernel32`、`user32`、`ucrtbase`、`d3d11`、`mfplat`、`vulkan-1`、`api-ms-win-*` 等），将剩余运行时 DLL 收敛至 `<output-dir>/bin/`。
   - **macOS**：递归解析 `otool -L`，跳过 `/System/` 与 `/usr/lib/`，将第三方 `.dylib` 收敛至 `<output-dir>/lib/`，使用 `install_name_tool` 改写为 `@executable_path/../lib/` 并执行 ad-hoc `codesign`。
   - **Linux**：解析 `ldd`，跳过 glibc/核心系统库与 `libvulkan.so*`/`libX11*`/`libGL*`，将第三方 `.so` 收敛至 `<output-dir>/lib/`，并通过 `patchelf --set-rpath '$ORIGIN/../lib'` 固化查找路径。
3. 自动调用 `scripts/package/generate-notices.py`，扫描根目录 `LICENSE`、`LICENSE-COMMERCIAL.md` 及 `third_party/`（ThorVG、Lua 5.4、miniz、nlohmann/json、FreeType 2 (FTL)、HarfBuzz (Old MIT)、SheenBidi (Apache-2.0)、libunibreak (Zlib)）并补充 FFmpeg / OpenColorIO 声明，生成 `<output-dir>/share/yacut/licenses/THIRD_PARTY_NOTICES.txt`。

### 4.3 开源许可合规门禁（`scripts/build/verify-license.py`）

```bash
# 商业版门禁：一旦发现任何 GPL 动态库立即失败（exit 1）
python scripts/build/verify-license.py --target build/dist --flavor commercial

# 开源 AGPL 版盘点：输出所有检测到的第三方动态库并正常通过（exit 0）
python scripts/build/verify-license.py --target build/dist --flavor agpl --json
```

脚本结合 `objdump` / `ldd` / `readelf` / `otool` 与目录内动态库文件名扫描，在 `commercial` 模式下严格拦截 `x264`、`x265`、`xvid`、`postproc`、`libgpl`、`avisynth` 等 GPL 传染性组件以及 `graphite2`、`fribidi`、`glib-2.0`、`gobject-2.0`、`pango`、`cairo` 等文本/排版栈 LGPL/GPL 泄漏依赖。**商业发版必须搭配 LGPL 构建的 FFmpeg 方可通过此门禁。**

### 4.4 发布归档与校验和生成（`scripts/package/package-release.py`）

```bash
python scripts/package/package-release.py \
  --dist-dir build/dist \
  --out-dir dist \
  --flavor agpl
```

- 自动从 `CMakeLists.txt` 的 `project(YACut VERSION ...)` 读取版本号（亦可通过 `--version <ver>` 显式覆盖）。
- 生成含单一顶层目录的 `.zip`（Windows）或 `.tar.gz`（Linux/macOS），并在 `--out-dir` 下生成标准格式的 `SHA256SUMS.txt`。

---

## 5. 离线冒烟验收与终端部署

### 5.1 脱离开发机 PATH 的离线冒烟验收（`scripts/deploy/smoke-test-dist.py`）

在发版归档前，必须证明打包产物**完全脱离开发机工具链环境**仍可独立运行：

```bash
python scripts/deploy/smoke-test-dist.py --dist-dir build/dist
```

该脚本会在**严格裁剪后的极简环境变量**下启动 `<dist-dir>/bin/yacut(.exe)`：
- **Windows**：`PATH` 仅保留 `C:\Windows\System32;C:\Windows`（保留 `SystemRoot`/`TEMP`/`TMP`，彻底剔除 MSYS2/UCRT64/MinGW/vcpkg）。
- **macOS / Linux**：`PATH` 仅保留 `/usr/bin:/bin`，并清空 `LD_LIBRARY_PATH` / `DYLD_LIBRARY_PATH`。

并依次校验退出码为 `0` 及 JSON 输出合法性：
1. `yacut --version --json`
2. `yacut doctor --json`
3. `yacut presets --json`
4. `yacut probe <sample.mp4> --json`
5. `yacut validate <sample-draft.json> --json`
6. `yacut inspect-video <sample.mp4> --at 500 -o <tmp>/frame.png --json`
7. `yacut export <sample-draft.json> --in 0 --out 500 --cpu --json`

针对已由 `scripts/package/bundle.py` 安装收敛的 C++20 SDK 产物，可使用 `scripts/deploy/smoke-test-sdk.py` 执行端到端外部工程消费验收：脚本在临时目录中**仅依赖安装前缀**（`include/`、`lib/cmake/YACut/`、`lib/`、`bin/`）构建独立 CMake 工程，严格校验公开头文件传递闭环（如 `yacut/config.hpp`、`yacut/sdk.hpp`、`yacut/editor/editor.hpp` 及其传递依赖如 `frame_output.hpp` / `export_checkpoint.hpp` 与平台后端头文件无缺失）、`find_package(YACut CONFIG REQUIRED)` 链接 `YACut::yacut` 符号导出，以及运行期 `yacut::register_default_backends()` 与 `probe_media()` 自检；发版前也可通过 `scripts/build/release-gate.py` 一键串联本地发版门禁：

```bash
# C++20 SDK 离线消费冒烟测试
python scripts/deploy/smoke-test-sdk.py --sdk-dir build/dist

# 一键执行本地发版质量门禁
python scripts/build/release-gate.py
```

### 5.2 终端用户安装脚本

- **Windows（PowerShell 5.1+）**
  ```powershell
  # 默认安装至 $env:LOCALAPPDATA\YACut，校验 SHA256 并加入用户 PATH
  .\scripts\deploy\install-yacut.ps1 `
    -Archive .\yacut-0.1.0-windows-x64-agpl.zip `
    -Sha256 .\SHA256SUMS.txt `
    -AddToPath

  # 管理员权限全机安装
  .\scripts\deploy\install-yacut.ps1 `
    -Archive .\yacut-0.1.0-windows-x64-agpl.zip `
    -InstallDir "C:\Program Files\YACut" `
    -AddToPath
  ```
- **Linux / macOS（Bash）**
  ```bash
  # 默认安装至 /usr/local/lib/yacut 并建立 /usr/local/bin/yacut 软链接
  ./scripts/deploy/install-yacut.sh \
    --archive ./yacut-0.1.0-linux-x64-agpl.tar.gz \
    --sha256 ./SHA256SUMS.txt

  # 无 root 权限安装到用户目录并写入 PATH
  ./scripts/deploy/install-yacut.sh \
    --archive ./yacut-0.1.0-linux-x64-agpl.tar.gz \
    --prefix "$HOME/.local" \
    --add-to-path
  ```

安装脚本完成后会自动执行 `yacut --version` 确认安装可用。

### 5.3 Linux Docker 容器交付（`Dockerfile`）

```bash
# 构建默认 AGPL 镜像
docker build -t yacut-cli:latest .

# 构建 Commercial 镜像（需配合 LGPL FFmpeg 基础源）
docker build \
  --build-arg YACUT_FLAVOR=commercial \
  --build-arg YACUT_ALLOW_GPL_CODECS=OFF \
  -t yacut-cli:commercial .

# 无头运行自检与导出（挂载宿主机素材目录至 /work）
docker run --rm yacut-cli:latest --version --json
docker run --rm yacut-cli:latest doctor --json
docker run --rm -v "$(pwd):/work" yacut-cli:latest validate /work/draft.json --json
```

### 5.4 本地与合入前质量验证门禁

除 `scripts/build/release-gate.py` 串联的发版打包门禁外，日常开发与合入主干前应按需通过以下标准验证门禁：

| 门禁项 | 标准命令 | 验收标准 |
| --- | --- | --- |
| **`dev` 构建 + 全量 CTest** | `python scripts/build/build.py --preset dev` | `-Werror` 零编译警告，全量单元、冒烟与 6 组 Fuzz 语料回归 `ctest` 全绿 |
| **ASan + UBSan（+ LSan）** | `python scripts/build/build.py --preset asan-ubsan` | 零内存越界/泄漏/UB（配合 `tests/lsan.supp`）；并发变更同步跑 `--preset tsan` |
| **增量 `clang-tidy` 静态分析** | `python3 scripts/ci/clang-tidy-diff.py --build-dir build/dev --base origin/master` | 本次变更 `.cpp` 及 include 变更头文件的 TU `--warnings-as-errors=*` 零诊断（Objective-C++ `.mm` 在 Linux 自动列出跳过） |
| **代码重复度双门禁（`jscpd`）** | `python3 scripts/ci/jscpd-check.py --target src --threshold 0.5 --base origin/master --max-new-clones 0` | `src/` 全量重复率 `<= 0.5%` 且本次改动行 `0` 新增克隆（无 Node.js 环境时提示并优雅返回 0） |
| **iOS 15+ 零警告构建（macOS）** | `./scripts/ios/build-ios-preview.sh --sim && ./scripts/ios/build-ios-preview.sh --device` | C++ 核心开启 `YACUT_WARNINGS_AS_ERRORS=ON` + `GPL=OFF`，`YACut.framework` 与 `YACutPreview.app` 零警告编过；发版前追加 `--xcframework --release` |
| **Android 8.0+ 零警告构建** | `cmake --preset android-arm64 && cmake --build --preset android-arm64 && ./scripts/android/build-android-preview.sh` | C++ 核心开启 `YACUT_WARNINGS_AS_ERRORS=ON` + `GPL=OFF` + 纯 LGPL FFmpeg，`yacut-sdk-debug.aar` 与 `app-debug.apk` 零警告编过（`arm64-v8a` 16KB ELF 对齐）；发版前追加 `--sdk-only --release` |

---

## 6. 自动化发版流程（GitHub Actions）

仓库内置两条 GitHub Actions 流水线，全面复用本地脚本，保证本地与 CI 行为一致。

### 6.1 持续集成（`.github/workflows/ci.yml`）

- **触发条件**：推送至 `master` / `main` 分支，或针对上述分支的 Pull Request（启用同分支 `concurrency` 自动取消旧运行）。
- **核心 Job（4 路并行门禁）**：
  1. **`build-and-test`**：三端矩阵（`ubuntu-24.04` GCC、`macos-15` Clang、`windows-latest` `msys2/setup-msys2@v2` UCRT64），执行依赖安装、`scripts/env/check-env.py` 环境预检、`scripts/build/build.py --preset dev`（`-Werror` 零警告）与全量 `ctest`、Linux 增量 `scripts/ci/clang-tidy-diff.py` 及 `bundle.py` + `smoke-test-sdk.py`；失败时自动上传 `build/dev/Testing/Temporary/**` 与 `CMakeConfigureLog.yaml` 日志 Artifact。
  2. **`clang-tidy-diff`**：在 `ubuntu-24.04` 上运行 `scripts/ci/clang-tidy-diff.py`（新增与修改代码零告警）以及可选的 `scripts/ci/jscpd-check.py --target src --threshold 0.5 --max-new-clones 0` 重复度双门禁。
  3. **`sanitizers-and-fuzz`**：在 Linux（Clang）下执行 `asan-ubsan`（配合 `tests/lsan.supp`）、`tsan`（配合 `tests/tsan.supp`）回归及 `fuzz` 预设下的 6 个 LibFuzzer 目标 10s 冒烟。
  4. **`windows-msvc-sdk`**：在 Windows MSVC 环境下构建与验证 `/W4 /WX` 零警告及 C++20 `YACut::yacut` SDK 消费闭环。

### 6.2 自动化发版（`.github/workflows/release.yml`）

- **触发条件**：
  - 推送语义化版本标签 `v*.*.*`（例如 `v0.1.0` 默认触发 `agpl` 发版；标签包含 `-commercial` 如 `v0.1.0-commercial` 则自动切换为 `commercial`）。
  - 手动触发 `workflow_dispatch`，可在界面中选择 `flavor`（`agpl` 或 `commercial`），用于发版前预演与产物抽检。
- **流水线阶段**：
  1. **`build-and-package`（三端并行矩阵）**：
     - 安装依赖并执行 `scripts/env/check-env.py`
     - `scripts/build/build.py --preset release-<flavor>`
     - `scripts/package/bundle.py --build-dir build/release-<flavor> --output-dir build/dist --flavor <flavor>`
     - `scripts/build/verify-license.py --target build/dist --flavor <flavor>`
     - `scripts/deploy/smoke-test-dist.py --dist-dir build/dist`
     - `scripts/deploy/smoke-test-sdk.py --sdk-dir build/dist`
     - `scripts/package/package-release.py --dist-dir build/dist --out-dir dist --flavor <flavor>`
     - 上传单平台归档与校验和 Artifact。
  2. **`publish-release`（汇总发布）**：
     - 下载三端全部 `.zip` / `.tar.gz` 归档，重新汇聚生成全平台统一的 `SHA256SUMS.txt` 并留存完整 Artifact。
     - 当由 `v*.*.*` 标签触发时，通过 `softprops/action-gh-release@v2` 自动创建或更新 GitHub Release（附带全部平台归档、`SHA256SUMS.txt` 与自动生成的 Release Notes）。

### 6.3 标准发版操作清单

1. 更新 `CMakeLists.txt` 中的 `project(YACut VERSION <X.Y.Z> ...)` 并合并至主干，确认 `CI` 三端全绿。
2. 创建并推送版本标签：
   ```bash
   git tag -a v0.1.0 -m "Release v0.1.0"
   git push origin v0.1.0
   ```
3. 在 GitHub Actions 中确认 `Release` 流水线三端构建、许可门禁、干净 PATH 冒烟与 `publish-release` 全部通过。
4. 在 GitHub Releases 页面核对三端压缩包与 `SHA256SUMS.txt`，对外发布。
