if(NOT TARGET yacut::ffmpeg)
  message(FATAL_ERROR "YACUT_BUILD_DESKTOP_PREVIEW 需要 FFmpeg 容器与软解码支持")
endif()

add_executable(yacut_macos_preview main.cpp)
set_target_properties(yacut_macos_preview PROPERTIES
  OUTPUT_NAME yacut_macos_preview)
target_include_directories(yacut_macos_preview PRIVATE ${PROJECT_SOURCE_DIR}/apps)
target_link_libraries(yacut_macos_preview PRIVATE
  yacut::platform_macos yacut::editor yacut::ffmpeg)
yacut_set_project_options(yacut_macos_preview)
