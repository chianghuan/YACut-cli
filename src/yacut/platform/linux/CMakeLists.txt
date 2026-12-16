# Linux 平台后端（桌面与嵌入式无头 CLI 共用：NVDEC/VA-API/V4L2 M2M 硬编硬解 + ALSA/PipeWire 音频输出 + Vulkan 离屏渲染）。

find_package(Threads REQUIRED)

add_library(yacut_platform_linux STATIC
  alsa_audio_output.cpp
  linux_backends.cpp
)
add_library(yacut::platform_linux ALIAS yacut_platform_linux)

target_include_directories(yacut_platform_linux PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(yacut_platform_linux
  PUBLIC yacut::platform_common
  PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

if(YACUT_FFMPEG_FOUND)
  target_link_libraries(yacut_platform_linux PRIVATE yacut::ffmpeg)
  target_compile_definitions(yacut_platform_linux PRIVATE YACUT_HAS_LINUX_HW_CODEC=1)
endif()

if(YACUT_VULKAN_FOUND)
  find_package(Vulkan REQUIRED)
  target_link_libraries(yacut_platform_linux
    PUBLIC yacut::platform_vulkan
    PRIVATE Vulkan::Vulkan)
  target_include_directories(yacut_platform_linux SYSTEM PRIVATE ${Vulkan_INCLUDE_DIRS})
  target_compile_definitions(yacut_platform_linux PUBLIC YACUT_HAS_VULKAN=1)
endif()

yacut_set_project_options(yacut_platform_linux)
