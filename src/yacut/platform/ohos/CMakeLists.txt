# HarmonyOS (OHOS) 平台后端（API 12+：OHNativeWindow + Vulkan SwapChain / CPU 兜底、OHAudio、AVCodec Kit）。

if(OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  add_library(yacut_platform_ohos STATIC
    ohos_video_surface.cpp
    ohos_audio_output.cpp
    ohos_video_decoder.cpp
    ohos_video_encoder.cpp
    ohos_backends.cpp
  )
  add_library(yacut::platform_ohos ALIAS yacut_platform_ohos)

  target_include_directories(yacut_platform_ohos
    PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  )
  target_link_libraries(yacut_platform_ohos
    PUBLIC
      yacut::core
      yacut::hal
      yacut::platform_common
    PRIVATE
      ohaudio
      native_media_codecbase
      native_media_vdec
      native_media_venc
      native_media_core
      native_window
      hilog_ndk.z
  )
  if(YACUT_VULKAN_FOUND)
    target_link_libraries(yacut_platform_ohos PUBLIC yacut::platform_vulkan)
  endif()
  yacut_set_project_options(yacut_platform_ohos)
else()
  add_library(yacut_platform_ohos INTERFACE)
  add_library(yacut::platform_ohos ALIAS yacut_platform_ohos)
  target_link_libraries(yacut_platform_ohos INTERFACE yacut::platform_common)
endif()
