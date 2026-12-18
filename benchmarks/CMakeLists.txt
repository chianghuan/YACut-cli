set(YACUT_BENCH_SOURCES
  src/main.cpp
  src/bench_harness.cpp
  src/bench_memory.cpp
  src/bench_core.cpp
  src/bench_gpu.cpp
  src/bench_lottie.cpp
  src/bench_playback_scrub.cpp
  src/bench_e2e.cpp
)

if(APPLE AND TARGET yacut::platform_apple)
  list(APPEND YACUT_BENCH_SOURCES src/bench_memory_apple.mm)
  set_source_files_properties(src/bench_memory_apple.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()

add_executable(yacut_benchmark ${YACUT_BENCH_SOURCES})

target_include_directories(yacut_benchmark PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(yacut_benchmark PRIVATE
  yacut::core
  yacut::effect
  yacut::hal
  yacut::pipeline
  yacut::ffmpeg
  yacut::editor
  yacut::platform_common
)

find_package(Git QUIET)
set(YACUT_BENCH_GIT_COMMIT "unknown")
if(GIT_FOUND)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    OUTPUT_VARIABLE YACUT_BENCH_GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
endif()

target_compile_definitions(yacut_benchmark PRIVATE
  YACUT_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
  YACUT_GIT_COMMIT="${YACUT_BENCH_GIT_COMMIT}"
)

if(WIN32)
  target_link_libraries(yacut_benchmark PRIVATE yacut::platform_windows psapi)
endif()

if(APPLE AND TARGET yacut::platform_apple)
  target_link_libraries(yacut_benchmark PRIVATE yacut::platform_apple)
  target_compile_definitions(yacut_benchmark PRIVATE YACUT_HAS_METAL=1)
endif()

if(TARGET yacut::platform_vulkan)
  target_link_libraries(yacut_benchmark PRIVATE yacut::platform_vulkan)
  target_compile_definitions(yacut_benchmark PRIVATE YACUT_HAS_VULKAN=1)
endif()

yacut_set_project_options(yacut_benchmark)
