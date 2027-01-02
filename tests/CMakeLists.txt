add_library(yacut_test_support INTERFACE)
target_include_directories(yacut_test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(yacut_test_support INTERFACE yacut::core yacut::hal)

add_executable(yacut_unit_tests
  support/test_main.cpp
  unit/audio_layout_test.cpp
  unit/audio_output_test.cpp
  unit/audio_effect_test.cpp
  unit/time_stretch_test.cpp
  unit/cancellation_flow_test.cpp
  unit/timeline_test.cpp
  unit/frame_table_test.cpp
  unit/frame_cursor_test.cpp
  unit/mock_video_encoder_test.cpp
  unit/mock_backends_test.cpp
  unit/muxer_test.cpp
  unit/backend_registry_test.cpp
  unit/color_analysis_test.cpp
  unit/core_smoke_test.cpp
  unit/coroutine_smoke_test.cpp
  unit/coroutine_task_test.cpp
  unit/clip_demuxer_test.cpp
  unit/draft_asset_test.cpp
  unit/draft_history_test.cpp
  unit/draft_loader_test.cpp
  unit/draft_model_test.cpp
  unit/draft_path_test.cpp
  unit/draft_subtitle_test.cpp
  unit/draft_transition_test.cpp
  unit/draft_validator_test.cpp
  unit/generator_and_multi_outlet_plan_test.cpp
  unit/anim_track_test.cpp
  unit/packet_prefetch_test.cpp
  unit/epoch_cancel_test.cpp
  unit/error_trace_test.cpp
  unit/output_sink_test.cpp
  unit/paced_pipeline_test.cpp
  unit/executor_test.cpp
  unit/serial_executor_test.cpp
  unit/frame_allocator_test.cpp
  unit/frame_ref_test.cpp
  unit/keyframe_index_test.cpp
  unit/observability_test.cpp
  unit/platform_queue_executor_test.cpp
  unit/render_plan_test.cpp
  unit/renderer_test.cpp
  unit/effect_params_test.cpp
  unit/effect_package_test.cpp
  unit/lua_effect_evaluator_test.cpp
  unit/scrub_planner_test.cpp
  unit/timer_executor_test.cpp
  unit/token_admission_test.cpp
  unit/token_pump_test.cpp
  unit/transport_test.cpp
  unit/thread_name_test.cpp
  unit/video_decoder_test.cpp
  unit/clip_decoder_test.cpp
  unit/clip_session_manager_test.cpp
  unit/subtitle_codec_test.cpp
  unit/lua_vector_dsl_test.cpp
)

target_link_libraries(yacut_unit_tests PRIVATE yacut_test_support yacut::vector yacut::text yacut::effect yacut::pipeline yacut_hal_mock)
target_compile_definitions(yacut_unit_tests PRIVATE
  YACUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
yacut_set_project_options(yacut_unit_tests)

target_sources(yacut_unit_tests PRIVATE
  unit/blend_mode_test.cpp
  unit/desktop_renderer_test.cpp
)
target_link_libraries(yacut_unit_tests PRIVATE yacut::platform_common)

if(WIN32)
  target_sources(yacut_unit_tests PRIVATE
    unit/mf_audio_codec_test.cpp
    unit/wic_image_decoder_test.cpp
    unit/win32_display_color_test.cpp
  )
  if(YACUT_BUILD_DESKTOP_PREVIEW)
    target_sources(yacut_unit_tests PRIVATE
      unit/desktop_window_test.cpp
      ${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_window.cpp
      ${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_surface.cpp
    )
    if(TARGET yacut::platform_vulkan AND YACUT_VULKAN_INCLUDE_DIRS)
      target_include_directories(yacut_unit_tests SYSTEM PRIVATE ${YACUT_VULKAN_INCLUDE_DIRS})
      target_compile_definitions(yacut_unit_tests PRIVATE VK_NO_PROTOTYPES)
    endif()
  endif()
  target_link_libraries(yacut_unit_tests PRIVATE yacut::platform_windows)
elseif(YACUT_BUILD_DESKTOP_PREVIEW AND APPLE AND NOT IOS)
  target_sources(yacut_unit_tests PRIVATE
    unit/macos_window_test.cpp
  )
  target_link_libraries(yacut_unit_tests PRIVATE yacut::platform_macos)
  target_compile_definitions(yacut_unit_tests PRIVATE YACUT_HAS_MACOS_DESKTOP_AUDIO=1)
endif()

# Linux 平台后端（Vulkan 离屏渲染 + ALSA 音频 + 硬编硬解）：供 GPU 相关用例注册后端。
# 无 GPU 的机器上渲染器创建会失败并按契约回退 CPU 渲染器，不影响无头 CI。
if(TARGET yacut::platform_linux)
  target_link_libraries(yacut_unit_tests PRIVATE yacut::platform_linux)
  target_compile_definitions(yacut_unit_tests PRIVATE YACUT_TEST_HAS_LINUX_BACKENDS=1)
endif()

if(TARGET yacut::platform_vulkan)
  target_sources(yacut_unit_tests PRIVATE
    unit/vulkan_renderer_test.cpp
  )
  target_link_libraries(yacut_unit_tests PRIVATE yacut::platform_vulkan)
  target_compile_definitions(yacut_unit_tests PRIVATE YACUT_TEST_HAS_VULKAN=1)
endif()

# 容器与软解码用例只在检测到 FFmpeg 时注册；无 FFmpeg 环境下核心模块测试照常运行。
if(YACUT_FFMPEG_FOUND)
  target_sources(yacut_unit_tests PRIVATE
    unit/audio_encoder_test.cpp
    unit/encoded_packet_test.cpp
    unit/media_stream_reader_test.cpp
    unit/mux_test.cpp
    unit/parameter_sets_test.cpp
    unit/sample_converter_test.cpp
    unit/soft_audio_decoder_test.cpp
    unit/soft_video_decoder_test.cpp
    unit/soft_video_encoder_test.cpp
    unit/time_mapping_test.cpp
    unit/timestamp_editlist_test.cpp
  )
  # 容器测试直接构造原生包验证所有权；FFmpeg 头按 SYSTEM 引入，避免触发 -Werror。
  target_include_directories(yacut_unit_tests SYSTEM PRIVATE ${YACUT_FFMPEG_INCLUDE_DIRS})
  target_link_libraries(yacut_unit_tests PRIVATE yacut::ffmpeg)

  # 编辑器层依赖 ffmpeg 读取/解码，其用例随 ffmpeg 一起注册。
  target_sources(yacut_unit_tests PRIVATE
    unit/audio_analyze_test.cpp
    unit/audio_analysis_diagnostics_test.cpp
    unit/audio_pipeline_test.cpp
    unit/display_orientation_test.cpp
    unit/editor_test.cpp
    unit/lifecycle_recovery_test.cpp
    unit/effect_gpu_cache_test.cpp
    unit/generator_multi_outlet_e2e_test.cpp
    unit/transition_yafx_e2e_test.cpp
    unit/mask_apply_test.cpp
    unit/layer_geometry_test.cpp
    unit/exporter_test.cpp
    unit/export_resume_test.cpp
    unit/subtitle_export_test.cpp
    unit/text_subtitle_e2e_test.cpp
    unit/loudness_test.cpp
    unit/presets_test.cpp
    unit/grabber_and_extract_test.cpp
    unit/media_grabber_test.cpp
    unit/present_geometry_test.cpp
    unit/render_graph_e2e_test.cpp
    unit/soft_image_decoder_test.cpp
    unit/image_anim_icc_test.cpp
    unit/svg_image_decoder_test.cpp
    unit/lottie_decoder_test.cpp
    unit/alpha_video_export_test.cpp
    unit/aces_ocio_color_test.cpp
    unit/color_grade_test.cpp
    unit/clahe_test.cpp
    unit/video_codec_and_pixel_format_test.cpp
    unit/hdr_prores_color_test.cpp
    unit/hdr_zerocopy_export_test.cpp
    unit/hdr_display_and_webp_encode_test.cpp
    unit/epoch_barrier_test.cpp
    unit/video_surface_test.cpp
  )
  target_link_libraries(yacut_unit_tests PRIVATE yacut::editor)

  if(TARGET yacut_cli)
    target_sources(yacut_unit_tests PRIVATE
      unit/yacut_cli_test.cpp
    )
    target_include_directories(yacut_unit_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
    target_compile_definitions(yacut_unit_tests PRIVATE
      YACUT_CLI_EXE_PATH="$<TARGET_FILE:yacut_cli>")
    add_dependencies(yacut_unit_tests yacut_cli)
  endif()

  if(TARGET YACut::yacut)
    add_executable(yacut_cli_sdk_tests
      support/test_main.cpp
      unit/yacut_cli_sdk_test.cpp
    )
    target_include_directories(yacut_cli_sdk_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_include_directories(yacut_cli_sdk_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
    target_link_libraries(yacut_cli_sdk_tests PRIVATE YACut::yacut)
    target_compile_definitions(yacut_cli_sdk_tests PRIVATE
      YACUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    if(WIN32 AND YACUT_BUILD_SHARED)
      add_custom_command(TARGET yacut_cli_sdk_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:yacut>"
                "$<TARGET_FILE_DIR:yacut_cli_sdk_tests>"
        COMMENT "Copying $<TARGET_FILE_NAME:yacut> alongside yacut_cli_sdk_tests.exe"
        VERBATIM)
    endif()
    yacut_set_project_options(yacut_cli_sdk_tests)
    add_test(NAME yacut_cli_sdk_tests COMMAND yacut_cli_sdk_tests)
    set_tests_properties(yacut_cli_sdk_tests PROPERTIES
      WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
  endif()

  if(APPLE)
    target_sources(yacut_unit_tests PRIVATE
      unit/videotoolbox_decoder_test.cpp
      unit/videotoolbox_encoder_test.cpp
      unit/metal_renderer_test.cpp
      unit/metal_custom_shader_test.cpp
      unit/audiotoolbox_audio_codec_test.cpp
    )
    target_link_libraries(yacut_unit_tests PRIVATE yacut::platform_apple)
  endif()
endif()

add_test(NAME yacut_unit_tests COMMAND yacut_unit_tests)
# 软解端到端用例把裸 YUV 写到这里；未设置时用例退回系统临时目录。
set_tests_properties(yacut_unit_tests PROPERTIES
  ENVIRONMENT "YACUT_TEST_OUTPUT_DIR=${CMAKE_BINARY_DIR}/test_output"
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

# 引擎全契约冒烟与多线程压力测试套件（含死锁看门狗与结构化轨迹转储，可独立高频循环压测）。
if(YACUT_FFMPEG_FOUND)
  add_executable(yacut_engine_smoke_tests
    support/test_main.cpp
    unit/engine_smoke_player_test.cpp
    unit/engine_smoke_retarget_clone_test.cpp
    unit/engine_smoke_export_grab_test.cpp
    unit/engine_smoke_threading_contract_test.cpp
    unit/engine_smoke_adversarial_test.cpp
  )
  target_link_libraries(yacut_engine_smoke_tests PRIVATE
    yacut_test_support
    yacut::pipeline
    yacut::ffmpeg
    yacut::editor
    yacut::platform_common
    yacut_hal_mock
  )
  target_compile_definitions(yacut_engine_smoke_tests PRIVATE
    YACUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  if(WIN32)
    target_link_libraries(yacut_engine_smoke_tests PRIVATE yacut::platform_windows)
    if(YACUT_BUILD_DESKTOP_PREVIEW)
      target_sources(yacut_engine_smoke_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_window.cpp
        ${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_surface.cpp
      )
      if(TARGET yacut::platform_vulkan AND YACUT_VULKAN_INCLUDE_DIRS)
        target_include_directories(yacut_engine_smoke_tests SYSTEM PRIVATE ${YACUT_VULKAN_INCLUDE_DIRS})
        target_compile_definitions(yacut_engine_smoke_tests PRIVATE VK_NO_PROTOTYPES)
      endif()
    endif()
  endif()
  if(TARGET yacut::platform_vulkan)
    target_link_libraries(yacut_engine_smoke_tests PRIVATE yacut::platform_vulkan)
  endif()
  yacut_set_project_options(yacut_engine_smoke_tests)
  add_test(NAME yacut_engine_smoke_tests COMMAND yacut_engine_smoke_tests)
  set_tests_properties(yacut_engine_smoke_tests PROPERTIES
    ENVIRONMENT "YACUT_TEST_OUTPUT_DIR=${CMAKE_BINARY_DIR}/test_output"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
endif()

add_executable(font_infra_smoke_test
  support/test_main.cpp
  unit/font_infra_smoke_test.cpp
)
target_include_directories(font_infra_smoke_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(font_infra_smoke_test PRIVATE
  yacut_freetype
  yacut_harfbuzz
  yacut_sheenbidi
  yacut_libunibreak
)
yacut_set_project_options(font_infra_smoke_test)
add_test(NAME font_infra_smoke_test COMMAND font_infra_smoke_test)

add_executable(text_engine_test
  support/test_main.cpp
  unit/text_engine_test.cpp
)
target_include_directories(text_engine_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(text_engine_test PRIVATE yacut::text)
yacut_set_project_options(text_engine_test)
add_test(NAME text_engine_test COMMAND text_engine_test)

add_executable(shader_compiler_test
  support/test_main.cpp
  unit/shader_compiler_test.cpp
)
target_include_directories(shader_compiler_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(shader_compiler_test SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
target_compile_definitions(shader_compiler_test PRIVATE
  YACUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_link_libraries(shader_compiler_test PRIVATE
  yacut_test_support
  yacut::effect
)
if(TARGET yacut_cli_core)
  target_link_libraries(shader_compiler_test PRIVATE yacut::cli_core)
  target_compile_definitions(shader_compiler_test PRIVATE YACUT_HAS_CLI_CORE=1)
elseif(TARGET yacut_editor)
  target_link_libraries(shader_compiler_test PRIVATE yacut::editor)
endif()
if(APPLE AND TARGET yacut::platform_apple)
  target_link_libraries(shader_compiler_test PRIVATE yacut::platform_apple)
  target_compile_definitions(shader_compiler_test PRIVATE YACUT_HAS_APPLE_METAL_TEST=1)
endif()
if(TARGET yacut::platform_vulkan)
  target_link_libraries(shader_compiler_test PRIVATE yacut::platform_vulkan)
endif()
yacut_set_project_options(shader_compiler_test)
add_test(NAME shader_compiler_test COMMAND shader_compiler_test)
set_tests_properties(shader_compiler_test PROPERTIES
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

add_executable(skia_vector_renderer_test
  support/test_main.cpp
  unit/skia_vector_renderer_test.cpp
)
target_include_directories(skia_vector_renderer_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(skia_vector_renderer_test PRIVATE
  yacut_test_support
  yacut::vector
  yacut::text
  yacut::pipeline
)
if(APPLE AND TARGET yacut::platform_apple)
  target_link_libraries(skia_vector_renderer_test PRIVATE yacut::platform_apple)
endif()
if(TARGET yacut::platform_vulkan)
  target_link_libraries(skia_vector_renderer_test PRIVATE yacut::platform_vulkan)
  target_compile_definitions(skia_vector_renderer_test PRIVATE YACUT_TEST_HAS_VULKAN_RENDERER=1)
endif()
yacut_set_project_options(skia_vector_renderer_test)
add_test(NAME skia_vector_renderer_test COMMAND skia_vector_renderer_test)

if(YACUT_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()
