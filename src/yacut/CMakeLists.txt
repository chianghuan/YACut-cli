# YACut 内部分层：
#   core     平台无关核心：时间映射、流运行时、调度与同步，不含任何平台 SDK 头文件
#   effect   动态特效/转场资源包（.yafx）：Manifest 解析、SPIR-V 门禁、包缓存与 Uniform 求值
#   hal      平台抽象接口：解码/渲染/音频/编码等纯虚接口与描述结构，仅头文件
#   ffmpeg   容器读写与软解码：唯一允许引用 libav 的子树，缺失时整体跳过
#   pipeline 具体阶段实现：连接 core 的 Stage 契约与 hal 的编解码接口
#   platform 平台后端：macOS / Windows / iOS / Android / 通用 CPU 后端实现，单向依赖 core + hal
#   editor   草稿 -> 播放器门面：装配解码链、合成与播控（顶层汇总 core / hal / pipeline / ffmpeg / platform_common）

if(YACUT_BUILD_SHARED)
  # 仅作用域覆盖 src/yacut/ 内部子库，确保所有 YACUT_API 符号在编译内部目标时按 dllexport/default 导出；
  # apps/ 与外部消费者通过 YACut::yacut 的 INTERFACE_COMPILE_DEFINITIONS 获得 YACUT_SHARED=1（dllimport）。
  add_compile_definitions(YACUT_BUILDING_SHARED=1)
endif()

add_subdirectory(core)
add_subdirectory(hal)
add_subdirectory(vector)
add_subdirectory(text)
add_subdirectory(effect)
add_subdirectory(ffmpeg)
add_subdirectory(pipeline)
add_subdirectory(platform)
add_subdirectory(editor)

include(Version)
add_subdirectory(cli)

# ---- 对外聚合主库 YACut::yacut（支持动态库 / 静态库一键切换，窗口 UI 壳不进库） ----
if(TARGET yacut_editor)
  if(YACUT_BUILD_SHARED)
    add_library(yacut SHARED yacut_sdk_anchor.cpp)
    target_compile_definitions(yacut
      PUBLIC  YACUT_SHARED=1
      PRIVATE YACUT_BUILDING_SHARED=1
    )
  else()
    add_library(yacut STATIC yacut_sdk_anchor.cpp)
  endif()

  add_library(YACut::yacut ALIAS yacut)

  set_target_properties(yacut PROPERTIES
    OUTPUT_NAME "yacut"
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}"
  )

  target_compile_features(yacut PUBLIC cxx_std_20)

  # 仅通过 FILE_SET HEADERS 导出白名单公共 SDK 头文件（零内部头、零 third_party 头泄漏）。
  set(_yacut_public_headers
    "${PROJECT_SOURCE_DIR}/src/yacut/export.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/sdk.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/cli/cli.hpp"
    "${CMAKE_BINARY_DIR}/generated/yacut/config.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/animation/anim_track.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/audio_layout.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/backend/backend_registry.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/color_management.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/color_math.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/coroutine/frame_allocator.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/coroutine/task.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/cube_lut.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/dsp/loudness.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/error.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/executor/executor.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/executor/serial_executor.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/hdr_display_policy.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/layer_geometry.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/platform_profile.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/present_geometry.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/buffer_pool.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/cancel_view.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/effect_params.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/epoch_source.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/frame_output.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/frame_ref.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/media_clock.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/rational_fps.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/render_plan.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/request.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/transport.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/runtime/video_token.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/simd/pixel_kernels.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/timeline/timeline.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/trace/metrics.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/version.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/core/video_types.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/draft/draft_asset.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/draft/draft_history.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/draft/draft_loader.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/draft/draft_model.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/draft/draft_path.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/draft/draft_validator.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/editor.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/editor_content.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/export_checkpoint.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/exporter.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/grabber.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/media_audio_analyze.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/media_extract.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/media_grabber.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/media_probe.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/player.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/editor/presets.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/audio_decoder.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/audio_encoder.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/audio_output.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/encoded_packet.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/image_encoder.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/media_info.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/muxer.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/renderer.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/video_encoder.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/surface.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/hal/external_platform_buffer.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/platform/common/present_blit.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/text/font_registry.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/text/subtitle_codec.hpp"
    "${PROJECT_SOURCE_DIR}/src/yacut/text/subtitle_types.hpp"
  )

  if(TARGET yacut::platform_vulkan)
    list(APPEND _yacut_public_headers
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/vulkan/vulkan_gpu_context.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/vulkan/vulkan_swapchain.hpp"
    )
  endif()
  if(WIN32 AND TARGET yacut::platform_windows)
    list(APPEND _yacut_public_headers
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/mf_audio_decoder.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/mf_audio_encoder.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/wasapi_audio_output.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/windows_backends.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_display_color.hpp"
    )
  elseif(APPLE AND TARGET yacut::platform_apple)
    list(APPEND _yacut_public_headers
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/apple/apple_backends.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/apple/metal_layer_presenter.hpp"
    )
    if(IOS AND TARGET yacut::platform_ios)
      list(APPEND _yacut_public_headers
        "${PROJECT_SOURCE_DIR}/src/yacut/platform/ios/ios_audio_output.hpp"
        "${PROJECT_SOURCE_DIR}/src/yacut/platform/ios/ios_video_surface.hpp"
      )
    endif()
  elseif(ANDROID AND TARGET yacut::platform_android)
    list(APPEND _yacut_public_headers
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/android/aaudio_audio_output.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/android/android_backends.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/android/android_video_surface.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/android/mediacodec_video_decoder.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/android/mediacodec_video_encoder.hpp"
    )
  elseif((OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS") AND TARGET yacut::platform_ohos)
    list(APPEND _yacut_public_headers
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/ohos/ohos_audio_output.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/ohos/ohos_backends.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/ohos/ohos_video_decoder.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/ohos/ohos_video_encoder.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/ohos/ohos_video_surface.hpp"
    )
  elseif(UNIX AND TARGET yacut::platform_linux)
    list(APPEND _yacut_public_headers
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/linux/alsa_audio_output.hpp"
      "${PROJECT_SOURCE_DIR}/src/yacut/platform/linux/linux_backends.hpp"
    )
  endif()

  target_sources(yacut PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${PROJECT_SOURCE_DIR}/src" "${CMAKE_BINARY_DIR}/generated"
    FILES ${_yacut_public_headers}
  )

  # 内部静态子库全部以 PRIVATE 方式聚合进 libyacut；
  # 动态库模式下用 WHOLE_ARCHIVE 确保所有带 YACUT_API 的目标文件都被完整链接导出。
  set(_yacut_internal_libs
    yacut_cli_core
    yacut_platform_default
    yacut_editor
    yacut_core
    yacut_vector
    yacut_text
    yacut_pipeline
    yacut_effect
    yacut_ffmpeg
    yacut_platform_common
  )
  if(TARGET yacut_platform_vulkan)
    list(APPEND _yacut_internal_libs yacut_platform_vulkan)
  endif()
  if(WIN32 AND TARGET yacut_platform_windows)
    list(APPEND _yacut_internal_libs yacut_platform_windows)
  elseif(APPLE AND TARGET yacut_platform_apple)
    list(APPEND _yacut_internal_libs yacut_platform_apple)
    if(IOS AND TARGET yacut_platform_ios)
      list(APPEND _yacut_internal_libs yacut_platform_ios)
    endif()
  elseif(ANDROID AND TARGET yacut_platform_android)
    list(APPEND _yacut_internal_libs yacut_platform_android)
  elseif((OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS") AND TARGET yacut_platform_ohos)
    list(APPEND _yacut_internal_libs yacut_platform_ohos)
  elseif(UNIX AND TARGET yacut_platform_linux)
    list(APPEND _yacut_internal_libs yacut_platform_linux)
  endif()

  if(YACUT_BUILD_SHARED)
    if(MSVC OR APPLE)
      foreach(_lib IN LISTS _yacut_internal_libs)
        target_link_libraries(yacut PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${_lib}>")
      endforeach()
    else()
      # GNU ld / lld（Linux / MinGW）：CMake 3.28 对存在传递依赖的 WHOLE_ARCHIVE 会报冲突或重复展开
      # 同一静态库导致 multiple definition。这里用 --whole-archive 仅精确包裹每个内部 .a 一次，
      # 再以常规方式链接 ${_yacut_internal_libs} 以建立构建依赖并传递 FFmpeg/Vulkan/OCIO 等外部库。
      set(_yacut_whole_archive_files "")
      foreach(_lib IN LISTS _yacut_internal_libs)
        list(APPEND _yacut_whole_archive_files "$<TARGET_FILE:${_lib}>")
      endforeach()
      target_link_libraries(yacut PRIVATE
        "-Wl,--whole-archive"
        ${_yacut_whole_archive_files}
        "-Wl,--no-whole-archive"
        ${_yacut_internal_libs}
      )
    endif()
  else()
    # 静态 SDK 模式：保留内部子库的导出链路，由 Packaging.cmake 随 YACutTargets 一并安装至 lib/yacut_internal/。
    target_link_libraries(yacut PRIVATE ${_yacut_internal_libs})
    set(YACUT_STATIC_EXPORT_TARGETS
      ${_yacut_internal_libs}
      yacut_hal
      yacut_skia
      yacut_miniz
      yacut_lua54
      yacut_freetype
      yacut_harfbuzz
      yacut_sheenbidi
      yacut_libunibreak
      yacut_spirv_cross
      yacut_glslang
      CACHE INTERNAL "Internal targets exported alongside static YACut::yacut"
    )
  endif()

  yacut_set_project_options(yacut)
endif()
