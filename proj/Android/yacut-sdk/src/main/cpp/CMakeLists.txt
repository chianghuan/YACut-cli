cmake_minimum_required(VERSION 3.25)

project(yacut_android_jni LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Force PIC for all static YACut & third_party targets linked into libyacut_jni.so.
set(CMAKE_POSITION_INDEPENDENT_CODE ON CACHE BOOL "" FORCE)

# Enforce pure-LGPL, Android-safe build defaults for YACut core.
set(YACUT_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(YACUT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YACUT_BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
set(YACUT_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(YACUT_BUILD_DESKTOP_PREVIEW OFF CACHE BOOL "" FORCE)
set(YACUT_BUILD_IOS_PREVIEW OFF CACHE BOOL "" FORCE)
set(YACUT_ALLOW_GPL_CODECS OFF CACHE BOOL "" FORCE)
set(YACUT_ENABLE_OCIO OFF CACHE BOOL "" FORCE)
set(YACUT_ENABLE_VULKAN ON CACHE BOOL "" FORCE)

get_filename_component(YACUT_ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../../../.." ABSOLUTE)

add_subdirectory("${YACUT_ROOT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/yacut_core")

add_library(yacut_jni SHARED
  jni_cli.cpp
  jni_common.cpp
  jni_editor.cpp
  jni_player.cpp
  jni_exporter.cpp
  jni_grabber.cpp
  jni_probe.cpp
)

target_compile_features(yacut_jni PRIVATE cxx_std_20)
target_compile_options(yacut_jni PRIVATE
  -Wall
  -Wextra
  -Wpedantic
  $<$<BOOL:${YACUT_WARNINGS_AS_ERRORS}>:-Werror>
)

target_link_libraries(yacut_jni PRIVATE
  YACut::yacut
  android
  log
)

if(TARGET yacut::platform_android)
  target_link_libraries(yacut_jni PRIVATE yacut::platform_android)
endif()

target_link_options(yacut_jni PRIVATE
  -Wl,--gc-sections
  -Wl,-Bsymbolic
  -Wl,--exclude-libs,ALL
  -Wl,-z,max-page-size=16384
)
