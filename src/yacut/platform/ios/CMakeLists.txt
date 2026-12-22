# iOS 平台后端（复用 yacut::platform_apple 的 Metal / VideoToolbox / AudioToolbox / ImageIO，
# 补充 iOS 原生 CAMetalLayer 输出面与 RemoteIO AudioUnit + AVAudioSession 音频输出）。

if(IOS)
  add_library(yacut_platform_ios STATIC
    ios_video_surface.mm
    ios_audio_output.mm
  )
  add_library(yacut::platform_ios ALIAS yacut_platform_ios)

  set_target_properties(yacut_platform_ios PROPERTIES
    OBJCXX_STANDARD 20
    OBJCXX_STANDARD_REQUIRED ON
    OBJCXX_EXTENSIONS OFF
  )
  set_source_files_properties(
    ios_video_surface.mm
    ios_audio_output.mm
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
  )

  target_include_directories(yacut_platform_ios PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
  target_link_libraries(yacut_platform_ios
    PUBLIC
      yacut::core
      yacut::hal
      yacut::platform_common
      yacut::platform_apple
    PRIVATE
      "-framework UIKit"
      "-framework AVFoundation"
      "-framework AudioToolbox"
      "-framework CoreGraphics"
      "-framework Foundation"
      "-framework Metal"
      "-framework QuartzCore"
  )
  yacut_set_project_options(yacut_platform_ios)
else()
  add_library(yacut_platform_ios INTERFACE)
  add_library(yacut::platform_ios ALIAS yacut_platform_ios)
  target_link_libraries(yacut_platform_ios INTERFACE yacut::platform_common yacut::platform_apple)
endif()
