if(NOT TARGET YACut::yacut)
  message(WARNING "YACUT_BUILD_CLI 需要 YACut::yacut（FFmpeg 容器与编解码支持），跳过 yacut_cli。")
  return()
endif()

set(_yacut_cli_sources
  main.cpp
  preview_server/socket_utils.cpp
  preview_server/ws_protocol.cpp
  preview_server/ws_server.cpp
  preview_server/web_video_surface.cpp
  preview_server/thumbnail_service.cpp
  preview_server/export_runner.cpp
  preview_server/preview_session.cpp
  preview_server/preview_session_commands.cpp
  preview_server/preview_session_history.cpp
  preview_server/preview_session_http.cpp
  preview_server/preview_session_workspace.cpp
  preview_server/preview_server.cpp
  preview_server/platform_process.cpp
  preview_server/local_http_client.cpp
  preview_server/preview_session_store.cpp
  preview_server/preview_cli.cpp
)

if(APPLE)
  list(APPEND _yacut_cli_sources
    ${PROJECT_SOURCE_DIR}/src/yacut/platform/macos/coreaudio_output.cpp
  )
endif()

add_executable(yacut_cli ${_yacut_cli_sources})

set_target_properties(yacut_cli PROPERTIES
  OUTPUT_NAME "yacut"
)

target_include_directories(yacut_cli PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/apps
  ${PROJECT_SOURCE_DIR}/src
  ${PROJECT_SOURCE_DIR}/third_party
)

target_link_libraries(yacut_cli PRIVATE YACut::yacut)

if(WIN32)
  target_link_libraries(yacut_cli PRIVATE ws2_32)
  if(MINGW)
    target_link_options(yacut_cli PRIVATE -municode)
  endif()
  if(YACUT_BUILD_SHARED)
    add_custom_command(TARGET yacut_cli POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              "$<TARGET_FILE:yacut>"
              "$<TARGET_FILE_DIR:yacut_cli>"
      COMMENT "Copying $<TARGET_FILE_NAME:yacut> alongside yacut.exe"
      VERBATIM)
  endif()
elseif(APPLE)
  target_link_libraries(yacut_cli PRIVATE
    "-framework AudioToolbox"
    "-framework CoreAudio"
  )
endif()

yacut_set_project_options(yacut_cli)
