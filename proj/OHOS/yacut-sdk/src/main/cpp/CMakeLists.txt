# Copyright (c) 2026 Jiang Huan. All rights reserved.
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

cmake_minimum_required(VERSION 3.25)

project(yacut_ohos_napi LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Force PIC for all static YACut & third_party targets linked into libyacut_napi.so.
set(CMAKE_POSITION_INDEPENDENT_CODE ON CACHE BOOL "" FORCE)

# Enforce pure-LGPL, OHOS-safe build defaults for YACut core.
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

# Automatically locate cross-compiled LGPL FFmpeg for OHOS if built via scripts/build_ffmpeg_ohos.sh.
set(_yacut_ohos_abi "${OHOS_ARCH}")
if(NOT _yacut_ohos_abi)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_yacut_ohos_abi "arm64-v8a")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(_yacut_ohos_abi "x86_64")
  else()
    set(_yacut_ohos_abi "arm64-v8a")
  endif()
endif()

set(_yacut_ffmpeg_ohos_prefix "${YACUT_ROOT_DIR}/third_party/ffmpeg-ohos/${_yacut_ohos_abi}")
if(EXISTS "${_yacut_ffmpeg_ohos_prefix}/lib/cmake/FFMPEG/FFMPEGConfig.cmake")
  list(PREPEND CMAKE_PREFIX_PATH "${_yacut_ffmpeg_ohos_prefix}")
endif()

add_subdirectory("${YACUT_ROOT_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/yacut_core")

add_library(yacut_napi SHARED
  napi_common.cpp
  napi_editor.cpp
  napi_cli.cpp
  napi_init.cpp
)

target_compile_features(yacut_napi PRIVATE cxx_std_20)
target_compile_options(yacut_napi PRIVATE
  -Wall
  -Wextra
  -Wpedantic
  $<$<BOOL:${YACUT_WARNINGS_AS_ERRORS}>:-Werror>
)

target_link_libraries(yacut_napi PRIVATE
  YACut::yacut
  ace_napi.z
  ace_ndk.z
  native_window
  hilog_ndk.z
)

if(TARGET yacut::platform_ohos)
  target_link_libraries(yacut_napi PRIVATE yacut::platform_ohos)
endif()

target_link_options(yacut_napi PRIVATE
  -Wl,--gc-sections
  -Wl,-Bsymbolic
  -Wl,--exclude-libs,ALL
)
