# Windows 平台后端实现：
# - 无头模式默认编入：WIC 静态图片编解码、显示器色彩管理、WASAPI 音频与后端注册。
# - 开启 YACUT_BUILD_DESKTOP_PREVIEW 时额外编入：Win32 窗口与 Surface（含 Vulkan SwapChain）。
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
if(YACUT_BUILD_DESKTOP_PREVIEW)
  list(APPEND YACUT_PLATFORM_WINDOWS_SOURCES
    win32_window.cpp
    win32_surface.cpp
  )
endif()

add_library(yacut_platform_windows STATIC ${YACUT_PLATFORM_WINDOWS_SOURCES})

add_library(yacut::platform_windows ALIAS yacut_platform_windows)

target_include_directories(yacut_platform_windows PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(yacut_platform_windows
  PUBLIC yacut::platform_common
  PRIVATE user32 gdi32 ole32 windowscodecs d3d11 dxgi mscms mfplat mfuuid)
target_compile_definitions(yacut_platform_windows PRIVATE
  UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00)
if(YACUT_BUILD_DESKTOP_PREVIEW)
  target_compile_definitions(yacut_platform_windows PUBLIC YACUT_HAS_WIN32_SURFACE=1)
endif()

if(YACUT_VULKAN_FOUND)
  find_package(Vulkan REQUIRED)
  target_link_libraries(yacut_platform_windows
    PUBLIC yacut::platform_vulkan
    PRIVATE Vulkan::Vulkan)
  target_include_directories(yacut_platform_windows SYSTEM PRIVATE ${Vulkan_INCLUDE_DIRS})
  target_compile_definitions(yacut_platform_windows PUBLIC YACUT_HAS_VULKAN=1)
endif()

if(YACUT_FFMPEG_FOUND)
  target_link_libraries(yacut_platform_windows PRIVATE yacut::ffmpeg)
  target_compile_definitions(yacut_platform_windows PRIVATE YACUT_HAS_D3D11VA_DECODER=1)
endif()

yacut_set_project_options(yacut_platform_windows)
