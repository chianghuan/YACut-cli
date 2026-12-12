# iOS 平台后端目录（复用 yacut::platform_apple 的 VideoToolbox 等能力）。

add_library(yacut_platform_ios INTERFACE)
add_library(yacut::platform_ios ALIAS yacut_platform_ios)
target_link_libraries(yacut_platform_ios INTERFACE yacut::platform_common yacut::platform_apple)
