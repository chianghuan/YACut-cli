# Linux 平台后端预留目录（无头 CLI / VA-API / NVDEC-NVENC / Vulkan / PipeWire-ALSA）。

add_library(yacut_platform_linux INTERFACE)
add_library(yacut::platform_linux ALIAS yacut_platform_linux)
target_link_libraries(yacut_platform_linux INTERFACE yacut::platform_common)
