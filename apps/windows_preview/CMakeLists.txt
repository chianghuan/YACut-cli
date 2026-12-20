if(NOT TARGET YACut::yacut)
  message(FATAL_ERROR "YACUT_BUILD_DESKTOP_PREVIEW 需要 YACut::yacut（FFmpeg 容器与编解码支持）")
endif()

# 桌面预览应用仅链接公共 SDK 主库 YACut::yacut；Win32 窗口 UI 壳归应用层编译，不进库。
add_executable(yacut_windows_preview
  main.cpp
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_window.cpp
  ${PROJECT_SOURCE_DIR}/src/yacut/platform/windows/win32_surface.cpp
)
set_target_properties(yacut_windows_preview PROPERTIES
  OUTPUT_NAME yacut_windows_preview
)
target_include_directories(yacut_windows_preview PRIVATE
  ${PROJECT_SOURCE_DIR}/apps
  ${PROJECT_SOURCE_DIR}/src
)
target_compile_definitions(yacut_windows_preview PRIVATE
  UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00
)
target_link_libraries(yacut_windows_preview PRIVATE
  YACut::yacut
  user32
  gdi32
)
if(TARGET yacut::platform_vulkan AND YACUT_VULKAN_INCLUDE_DIRS)
  target_include_directories(yacut_windows_preview SYSTEM PRIVATE ${YACUT_VULKAN_INCLUDE_DIRS})
  target_compile_definitions(yacut_windows_preview PRIVATE VK_NO_PROTOTYPES)
endif()
if(MINGW)
  target_link_options(yacut_windows_preview PRIVATE -municode)
endif()
if(YACUT_BUILD_SHARED)
  add_custom_command(TARGET yacut_windows_preview POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:yacut>"
            "$<TARGET_FILE_DIR:yacut_windows_preview>"
    COMMENT "Copying $<TARGET_FILE_NAME:yacut> alongside yacut_windows_preview.exe"
    VERBATIM)
endif()
yacut_set_project_options(yacut_windows_preview)
