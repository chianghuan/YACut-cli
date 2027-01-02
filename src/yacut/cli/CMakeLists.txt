# CLI 解释器内核：下沉至 YACut::yacut，供桌面可执行壳、iOS SDK 与 Android SDK 共用。
# 依赖 yacut::editor；未找到 FFmpeg 时跳过（与 editor 子树保持一致）。

if(NOT TARGET yacut_editor)
  return()
endif()

add_library(yacut_cli_core STATIC
  audio_waveform_render.cpp
  cli_context.cpp
  cli_dispatch.cpp
  cli_tokenizer.cpp
  cmd_audio.cpp
  cmd_color.cpp
  cmd_draft.cpp
  cmd_effect.cpp
  cmd_history.cpp
  cmd_info.cpp
  cmd_inspect_video.cpp
  cmd_media.cpp
  cmd_validate_fonts.cpp
  inspect_visual_helpers.cpp
)

add_library(yacut::cli_core ALIAS yacut_cli_core)

target_include_directories(yacut_cli_core PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_include_directories(yacut_cli_core PRIVATE "${CMAKE_BINARY_DIR}/generated")
# vendored nlohmann/json 仅供 .cpp 内部序列化，按 SYSTEM PRIVATE 引入，零第三方头泄漏。
target_include_directories(yacut_cli_core SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)

target_compile_features(yacut_cli_core PUBLIC cxx_std_20)
target_link_libraries(yacut_cli_core
  PUBLIC yacut::editor
  PRIVATE yacut::platform_default yacut::vector
)

if(TARGET yacut_update_build_info)
  add_dependencies(yacut_cli_core yacut_update_build_info)
endif()

yacut_set_project_options(yacut_cli_core)
