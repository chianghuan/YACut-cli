# Android 平台后端（minSdk 26+：ANativeWindow + Vulkan SwapChain / CPU 兜底、AAudio、AMediaCodec）。

if(ANDROID)
  add_library(yacut_platform_android STATIC
    android_video_surface.cpp
    aaudio_audio_output.cpp
    mediacodec_video_decoder.cpp
    mediacodec_video_encoder.cpp
    android_backends.cpp
  )
  add_library(yacut::platform_android ALIAS yacut_platform_android)

  target_include_directories(yacut_platform_android
    PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  )
  target_link_libraries(yacut_platform_android
    PUBLIC
      yacut::core
      yacut::hal
      yacut::platform_common
    PRIVATE
      android
      aaudio
      mediandk
      log
  )
  if(YACUT_VULKAN_FOUND)
    target_link_libraries(yacut_platform_android PUBLIC yacut::platform_vulkan)
  endif()
  yacut_set_project_options(yacut_platform_android)
else()
  add_library(yacut_platform_android INTERFACE)
  add_library(yacut::platform_android ALIAS yacut_platform_android)
  target_link_libraries(yacut_platform_android INTERFACE yacut::platform_common)
endif()
