cmake_minimum_required(VERSION 3.25)

project(YACut VERSION 0.1.0 LANGUAGES C CXX)

# 单配置生成器（Ninja / Unix Makefiles）未显式传 CMAKE_BUILD_TYPE 时默认启用 RelWithDebInfo（-O2 -g），
# 避免误用 -O0 无优化编译导致 CPU 像素处理与实时播放严重卡顿。
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING
      "Choose the type of build (Debug, Release, RelWithDebInfo, MinSizeRel)." FORCE)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(YACUT_BUILD_TESTS "构建单元测试" ON)
option(YACUT_BUILD_FUZZERS "构建模糊测试目标（tests/fuzz/）" ON)
set(YACUT_FUZZER_ENGINE "standalone" CACHE STRING "Fuzzer 驱动引擎：standalone（跨平台 CTest 语料+变异回归）或 libfuzzer（Clang 持续模糊测试）")
set_property(CACHE YACUT_FUZZER_ENGINE PROPERTY STRINGS "standalone" "libfuzzer")
option(YACUT_ENABLE_ASAN "启用 AddressSanitizer" OFF)
option(YACUT_ENABLE_UBSAN "启用 UndefinedBehaviorSanitizer（致命模式）" OFF)
option(YACUT_ENABLE_TSAN "启用 ThreadSanitizer（与 ASan 互斥）" OFF)
option(YACUT_BUILD_BENCHMARKS "构建性能基准测试" OFF)
option(YACUT_WARNINGS_AS_ERRORS "把编译警告视为错误" ON)
option(YACUT_BUILD_DESKTOP_PREVIEW "构建桌面预览程序（仅开发用，支持 Windows / macOS）" OFF)
option(YACUT_BUILD_IOS_PREVIEW "构建 iOS 预览 App（apps/ios_preview，需在 iOS 构建模式下开启）" OFF)
option(YACUT_BUILD_CLI "构建独立命令行工具 yacut" ON)
option(YACUT_BUILD_SHARED "将主库 YACut::yacut 构建为动态库（OFF 时构建静态库）" ON)
option(YACUT_ALLOW_GPL_CODECS "允许 GPL 视频软编（libx264/libx265）；商业闭源发版必须设为 OFF" ON)
option(YACUT_REQUIRE_FFMPEG "强制要求 FFmpeg 可用（缺失时配置直接失败，防止 CI/发版静默跳过 SDK 与 CLI）" OFF)
option(YACUT_ENABLE_OCIO "桌面端启用 OpenColorIO v2（BSD-3，ACES 2.0 内置配置与外部 .ocio 加载；移动端自动关闭）" ON)
option(YACUT_RELEASE_ASSERT_OCIO "发布构建强制要求 OpenColorIO 可用（缺包时配置直接失败，防止发布物静默缺失色彩管理能力）" OFF)

if(APPLE)
  enable_language(OBJCXX)
endif()

# 源码中含中文注释与字符串字面量（如 static_assert 消息），统一按 UTF-8 解析。
# 该选项必须覆盖全部目标（含 third_party 与 tests），否则 MSVC 会按本地代码页解码，
# 表现为 C2001「常量中有换行符」这类难以定位的语法错误。
if(MSVC)
  add_compile_options(/utf-8)
endif()

include(Sanitizers)
include(ProjectOptions)
include(StaticAnalysis)

# 当产出动态库 libyacut 时，所有被聚合的内部静态子库与第三方静态库均需开启 PIC，
# 且统一以 YACUT_BUILDING_SHARED=1 编译，确保 YACUT_API 符号正确导出。
# Android 静态库最终会被链接进 libyacut_jni.so，同样必须开启 PIC。
if(YACUT_BUILD_SHARED OR ANDROID)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
if(YACUT_BUILD_SHARED)
  if(NOT WIN32)
    set(CMAKE_CXX_VISIBILITY_PRESET hidden)
    set(CMAKE_C_VISIBILITY_PRESET hidden)
    set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
  endif()
endif()

# Android 交叉编译自动发现预构建的纯 LGPL FFmpeg（third_party/ffmpeg-android/<ABI>），
# 并补充 macOS 宿主机工具路径（确保 Gradle 子进程能定位 glslangValidator 编译 Vulkan shader）。
if(ANDROID)
  set(_yacut_android_abi "${ANDROID_ABI}")
  if(NOT _yacut_android_abi)
    set(_yacut_android_abi "arm64-v8a")
  endif()
  set(_yacut_android_ffmpeg_root "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg-android/${_yacut_android_abi}")
  set(_yacut_android_ffmpeg_dir "${_yacut_android_ffmpeg_root}/lib/cmake/FFMPEG")
  if(EXISTS "${_yacut_android_ffmpeg_dir}/FFMPEGConfig.cmake")
    list(APPEND CMAKE_FIND_ROOT_PATH "${_yacut_android_ffmpeg_root}")
    if(NOT FFMPEG_DIR)
      set(FFMPEG_DIR "${_yacut_android_ffmpeg_dir}" CACHE PATH "Prebuilt Android LGPL FFmpeg CMake config directory")
    endif()
  endif()
  if(CMAKE_HOST_APPLE)
    foreach(_yacut_host_bin IN ITEMS "/opt/homebrew/bin" "/usr/local/bin" "$ENV{HOME}/.homebrew/bin")
      if(IS_DIRECTORY "${_yacut_host_bin}")
        list(APPEND CMAKE_PROGRAM_PATH "${_yacut_host_bin}")
      endif()
    endforeach()
  endif()
endif()

add_subdirectory(third_party/skia)
add_subdirectory(third_party/miniz)
add_subdirectory(third_party/lua54)
add_subdirectory(third_party/freetype)
add_subdirectory(third_party/harfbuzz)
add_subdirectory(third_party/sheenbidi)
add_subdirectory(third_party/libunibreak)
add_subdirectory(third_party/spirv_cross)
add_subdirectory(third_party/glslang)
add_subdirectory(src/yacut)

if(YACUT_BUILD_DESKTOP_PREVIEW)
  if(WIN32)
    add_subdirectory(apps/windows_preview)
  elseif(APPLE AND NOT IOS)
    add_subdirectory(apps/macos_preview)
  else()
    message(STATUS "桌面预览仅支持 Windows / macOS，跳过桌面预览目标。")
  endif()
endif()

if(YACUT_BUILD_IOS_PREVIEW AND IOS)
  add_subdirectory(apps/ios_preview)
endif()

if(YACUT_BUILD_CLI AND YACUT_FFMPEG_FOUND AND NOT IOS AND NOT ANDROID)
  add_subdirectory(apps/yacut_cli)
endif()

if(YACUT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
elseif(YACUT_BUILD_FUZZERS)
  enable_testing()
  add_subdirectory(tests/fuzz)
endif()

if(YACUT_BUILD_BENCHMARKS)
  add_subdirectory(benchmarks)
endif()

# 语言服务器（clangd / IDE 内置 C++ 索引）只在工作区根目录找 compile_commands.json，
# 这里在每次构建时同步一份，避免索引使用默认 C++17 导致 <coroutine> 不可用。
if(CMAKE_EXPORT_COMPILE_COMMANDS AND NOT ANDROID)
  add_custom_target(export_compile_commands ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/compile_commands.json"
    COMMENT "Syncing compile_commands.json to project root for language servers"
    VERBATIM)
endif()

include(Packaging)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/effects")
  install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/assets/effects/"
    DESTINATION share/yacut/effects
    FILES_MATCHING PATTERN "*.yafx"
  )
endif()

# 发布构建必须显式要求 OCIO 可用，否则「同一版本号，部分产物带 ACES/OCIO、部分不带」会静默发生，
# 且不会有任何日志提示。缺包时应在发布流程中失败，而不是变成用户的缺陷报告。
if(YACUT_RELEASE_ASSERT_OCIO AND NOT YACUT_OCIO_ENABLED)
  message(FATAL_ERROR
    "YACUT_RELEASE_ASSERT_OCIO=ON，但未找到可用的 OpenColorIO。\n"
    "  MSYS2/GCC：安装 mingw-w64-ucrt-x86_64-opencolorio\n"
    "  MSVC      ：指定 -DOpenColorIO_DIR=<MSVC 构建的 OpenColorIO cmake 目录>\n"
    "  或关闭 YACUT_RELEASE_ASSERT_OCIO 以允许无 OCIO 的构建。")
endif()
