if(NOT TARGET YACut::yacut)
  message(FATAL_ERROR "YACUT_BUILD_DESKTOP_PREVIEW 需要 YACut::yacut（FFmpeg 容器与编解码支持）")
endif()

# 桌面预览应用仅链接公共 SDK 主库 YACut::yacut；AppKit 窗口 UI 壳与音频壳归应用层编译，不进库。
add_executable(yacut_macos_preview
  main.cpp
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/coreaudio_output.cpp
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/cocoa_window.mm
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/cocoa_metal_presenter.mm
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/cocoa_surface.cpp
)
set_target_properties(yacut_macos_preview PROPERTIES
  OUTPUT_NAME yacut_macos_preview
  OBJCXX_STANDARD 20
  OBJCXX_STANDARD_REQUIRED ON
  OBJCXX_EXTENSIONS OFF
)
set_source_files_properties(
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/cocoa_window.mm
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/cocoa_metal_presenter.mm
  PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
)
target_include_directories(yacut_macos_preview PRIVATE
  ${PROJECT_SOURCE_DIR}/apps
  ${PROJECT_SOURCE_DIR}/src
)
target_link_libraries(yacut_macos_preview PRIVATE
  YACut::yacut
  "-framework Cocoa"
  "-framework CoreGraphics"
  "-framework QuartzCore"
  "-framework Metal"
  "-framework AudioToolbox"
  "-framework CoreAudio"
)
yacut_set_project_options(yacut_macos_preview)
