# Android 平台后端预留目录（MediaCodec / Vulkan-GLES / AAudio）。

add_library(yacut_platform_android INTERFACE)
add_library(yacut::platform_android ALIAS yacut_platform_android)
target_link_libraries(yacut_platform_android INTERFACE yacut::platform_common)
