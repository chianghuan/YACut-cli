if(NOT TARGET yacut::ffmpeg)
  message(FATAL_ERROR "YACUT_BUILD_DESKTOP_PREVIEW 需要 FFmpeg 容器与软解码支持")
endif()

add_executable(yacut_windows_preview main.cpp)
set_target_properties(yacut_windows_preview PROPERTIES
  OUTPUT_NAME yacut_windows_preview)
target_include_directories(yacut_windows_preview PRIVATE ${PROJECT_SOURCE_DIR}/apps)
target_link_libraries(yacut_windows_preview PRIVATE
  yacut::platform_windows yacut::editor yacut::ffmpeg)
if(MINGW)
  target_link_options(yacut_windows_preview PRIVATE -municode)
endif()
yacut_set_project_options(yacut_windows_preview)
