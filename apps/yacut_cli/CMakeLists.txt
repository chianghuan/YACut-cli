if(NOT TARGET yacut::editor)
  message(WARNING "YACUT_BUILD_CLI 需要 yacut::editor（FFmpeg 容器与编解码支持），跳过 yacut_cli。")
  return()
endif()

add_executable(yacut_cli
  main.cpp
  cli_commands.cpp
  cli_common.cpp
  cmd_info.cpp
  cmd_media.cpp
  cmd_draft.cpp
  cmd_audio.cpp
)

set_target_properties(yacut_cli PROPERTIES
  OUTPUT_NAME "yacut"
)

target_include_directories(yacut_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(yacut_cli SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)

target_link_libraries(yacut_cli PRIVATE yacut::editor yacut::build_info)

if(WIN32)
  target_link_libraries(yacut_cli PRIVATE yacut::platform_windows)
  target_compile_definitions(yacut_cli PRIVATE YACUT_CLI_HAS_WINDOWS_BACKENDS=1)
  if(MINGW)
    target_link_options(yacut_cli PRIVATE -municode)
  endif()
elseif(APPLE AND TARGET yacut::platform_apple)
  target_link_libraries(yacut_cli PRIVATE yacut::platform_apple)
  target_compile_definitions(yacut_cli PRIVATE YACUT_CLI_HAS_APPLE_BACKENDS=1)
elseif(TARGET yacut::platform_linux)
  target_link_libraries(yacut_cli PRIVATE yacut::platform_linux)
  target_compile_definitions(yacut_cli PRIVATE YACUT_CLI_HAS_LINUX_BACKENDS=1)
endif()

yacut_set_project_options(yacut_cli)
