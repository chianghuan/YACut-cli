# macOS 平台后端实现（AppKit 窗口/Surface + CoreAudio/AudioQueue 音频）。
# 仅本目录允许包含 Cocoa / CoreGraphics / AudioToolbox / CoreAudio 头文件。

add_library(yacut_platform_macos STATIC
  coreaudio_output.cpp
  cocoa_window.mm
  cocoa_metal_presenter.mm
  cocoa_surface.cpp
)

add_library(yacut::platform_macos ALIAS yacut_platform_macos)

set_target_properties(yacut_platform_macos PROPERTIES
  OBJCXX_STANDARD 20
  OBJCXX_STANDARD_REQUIRED ON
  OBJCXX_EXTENSIONS OFF
)

set_source_files_properties(cocoa_window.mm cocoa_metal_presenter.mm PROPERTIES
  COMPILE_OPTIONS "-fobjc-arc"
)

target_include_directories(yacut_platform_macos PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(yacut_platform_macos
  PUBLIC yacut::platform_common yacut::platform_apple
  PRIVATE
    "-framework Cocoa"
    "-framework CoreGraphics"
    "-framework QuartzCore"
    "-framework Metal"
    "-framework AudioToolbox"
    "-framework CoreAudio"
)
yacut_set_project_options(yacut_platform_macos)
