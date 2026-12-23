# 平台后端层：按目标平台明确分目录组织。
#
# 目录约定：
#   common/   跨平台参考/CPU 实现（零 OS SDK，所有平台可编译与单测）
#   apple/    Apple 共享原生后端（macOS & iOS 共用：VideoToolbox / ImageIO / Metal）
#   vulkan/   非 Apple 共享 GPU 后端（Windows / Linux / Android / 鸿蒙共用；零 OS SDK 依赖）
#   windows/  Windows 平台后端（Win32 窗口、Surface、WASAPI 音频、WIC 图片、显示器色彩管理）
#   macos/    macOS 平台后端（AppKit 窗口、Surface、CoreAudio 音频；开发期桌面预览）
#   ios/      iOS 平台后端预留（Metal / AudioUnit）
#   android/  Android 平台后端预留（未来 MediaCodec / Vulkan / AAudio）
#   linux/    Linux 平台后端预留（无头 CLI 一等公民；未来 VA-API / Vulkan / PipeWire）
#   ohos/     鸿蒙平台后端预留（未来 AVCodec Kit / Image Kit / OHAudio / Vulkan）

option(YACUT_ENABLE_VULKAN "在非 Apple 平台启用共享 Vulkan GPU 渲染后端" ON)

add_library(yacut_platform INTERFACE)
add_library(yacut::platform ALIAS yacut_platform)
target_link_libraries(yacut_platform INTERFACE yacut::hal)

add_subdirectory(common)

set(YACUT_VULKAN_FOUND FALSE)
if(NOT APPLE AND YACUT_ENABLE_VULKAN)
  add_subdirectory(vulkan)
endif()
set(YACUT_VULKAN_FOUND ${YACUT_VULKAN_FOUND} PARENT_SCOPE)

if(WIN32)
  add_subdirectory(windows)
elseif(APPLE)
  add_subdirectory(apple)
  add_subdirectory(ios)
  if(NOT IOS AND YACUT_BUILD_DESKTOP_PREVIEW)
    add_subdirectory(macos)
  endif()
elseif(ANDROID)
  add_subdirectory(android)
elseif(OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  add_subdirectory(ohos)
elseif(UNIX)
  add_subdirectory(linux)
endif()

# 统一默认平台后端注册库：供 yacut_cli_core 与聚合库 YACut::yacut 单向依赖，
# 避免静态库模式下（Linux GNU ld）libyacut.a <-> libyacut_cli_core.a 循环链接依赖。
add_library(yacut_platform_default STATIC
  default_backends.cpp
)
add_library(yacut::platform_default ALIAS yacut_platform_default)
target_include_directories(yacut_platform_default PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_link_libraries(yacut_platform_default PUBLIC yacut::core)
if(WIN32 AND TARGET yacut::platform_windows)
  target_link_libraries(yacut_platform_default PRIVATE yacut::platform_windows)
  target_compile_definitions(yacut_platform_default PRIVATE YACUT_SDK_HAS_WINDOWS_BACKENDS=1)
elseif(APPLE AND TARGET yacut::platform_apple)
  target_link_libraries(yacut_platform_default PRIVATE yacut::platform_apple)
  target_compile_definitions(yacut_platform_default PRIVATE YACUT_SDK_HAS_APPLE_BACKENDS=1)
elseif(ANDROID AND TARGET yacut::platform_android)
  target_link_libraries(yacut_platform_default PRIVATE yacut::platform_android)
  target_compile_definitions(yacut_platform_default PRIVATE YACUT_SDK_HAS_ANDROID_BACKENDS=1)
elseif((OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS") AND TARGET yacut::platform_ohos)
  target_link_libraries(yacut_platform_default PRIVATE yacut::platform_ohos)
  target_compile_definitions(yacut_platform_default PRIVATE YACUT_SDK_HAS_OHOS_BACKENDS=1)
elseif(UNIX AND TARGET yacut::platform_linux)
  target_link_libraries(yacut_platform_default PRIVATE yacut::platform_linux)
  target_compile_definitions(yacut_platform_default PRIVATE YACUT_SDK_HAS_LINUX_BACKENDS=1)
endif()
yacut_set_project_options(yacut_platform_default)
