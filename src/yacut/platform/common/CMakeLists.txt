# 跨平台参考与软渲染实现（无任何 OS SDK 依赖）。

add_library(yacut_platform_common STATIC
  cpu_renderer.cpp
  present_blit.cpp
)

add_library(yacut::platform_common ALIAS yacut_platform_common)

target_include_directories(yacut_platform_common PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_link_libraries(yacut_platform_common
  PUBLIC yacut::core yacut::hal)
yacut_set_project_options(yacut_platform_common)
