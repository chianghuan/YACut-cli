# Windows 平台后端实现：
# 仅包含进库的核心能力：WIC 静态图片编解码、显示器色彩管理、WASAPI 音频、MF 音频与后端注册。
# Win32 窗口 UI 壳（win32_window.cpp / win32_surface.cpp）归应用层（apps/windows_preview），不进库。
# 仅本目录允许包含 <windows.h> / WASAPI / COM / DXGI / Win32-Vulkan Surface 头文件。

set(YACUT_PLATFORM_WINDOWS_SOURCES
  mf_audio_decoder.cpp
  mf_audio_encoder.cpp
  wasapi_audio_output.cpp
  wic_image_decoder.cpp
  wic_image_encoder.cpp
  win32_display_color.cpp
  windows_backends.cpp
)

add_library(yacut_platform_windows STATIC ${YACUT_PLATFORM_WINDOWS_SOURCES})

add_library(yacut::platform_windows ALIAS yacut_platform_windows)

target_include_directories(yacut_platform_windows PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_link_libraries(yacut_platform_windows
  PUBLIC yacut::platform_common
  PRIVATE user32 gdi32 ole32 windowscodecs d3d11 dxgi mscms mfplat mfuuid)
target_compile_definitions(yacut_platform_windows PRIVATE
  UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00)

if(YACUT_VULKAN_FOUND)
  target_link_libraries(yacut_platform_windows PUBLIC yacut::platform_vulkan)
  target_include_directories(yacut_platform_windows SYSTEM PRIVATE ${YACUT_VULKAN_INCLUDE_DIRS})
  target_compile_definitions(yacut_platform_windows PRIVATE VK_NO_PROTOTYPES)
endif()

if(YACUT_FFMPEG_FOUND)
  target_link_libraries(yacut_platform_windows PRIVATE yacut::ffmpeg)
endif()

yacut_set_project_options(yacut_platform_windows)
