add_executable(yacut_benchmark
  yacut_benchmark.cpp
)

target_link_libraries(yacut_benchmark PRIVATE
  yacut::core
  yacut::hal
  yacut::pipeline
  yacut::ffmpeg
  yacut::editor
  yacut::platform_common
)

target_compile_definitions(yacut_benchmark PRIVATE
  YACUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)

if(EXISTS "${PROJECT_SOURCE_DIR}/src/yacut/core/color_management.hpp")
  target_compile_definitions(yacut_benchmark PRIVATE YACUT_BENCH_NEW_FEATURES=1)
endif()

if(WIN32)
  target_link_libraries(yacut_benchmark PRIVATE yacut::platform_windows)
endif()

if(TARGET yacut::platform_vulkan)
  target_link_libraries(yacut_benchmark PRIVATE yacut::platform_vulkan)
  target_compile_definitions(yacut_benchmark PRIVATE YACUT_HAS_VULKAN=1)
endif()

yacut_set_project_options(yacut_benchmark)
