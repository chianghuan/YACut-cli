# FindFFMPEG.cmake —— 定位 FFmpeg 容器 / 解码 / 重采样动态库。
#
# 只暴露本工程允许的四个组件：avformat / avcodec / avutil / swresample。
# 明确不查找 swscale（色彩转换归 video-compose-export，本项目禁止使用）。
#
# 输出：
#   FFMPEG_FOUND         是否找到
#   FFMPEG_INCLUDE_DIRS  头文件目录
#   FFMPEG_LIBRARIES     库文件列表
#   FFMPEG_VERSION       libavformat 版本
# 导入目标：
#   FFMPEG::FFMPEG       统一链接入口（导入目标的头目录按 SYSTEM 处理）

if(TARGET FFMPEG::FFMPEG)
  set(FFMPEG_FOUND TRUE)
  return()
endif()

# 1) CONFIG 模式优先：使用第三方或自建的 FFmpegConfig.cmake。
find_package(FFMPEG CONFIG QUIET)
if(NOT TARGET FFMPEG::FFMPEG AND FFMPEG_DIR)
  # Android NDK toolchain 将 CMAKE_FIND_ROOT_PATH_MODE_PACKAGE 设为 ONLY，
  # 当 FFMPEG_DIR 指向仓库内预构建目录时需要跳过 FIND_ROOT_PATH 过滤。
  find_package(FFMPEG CONFIG QUIET NO_CMAKE_FIND_ROOT_PATH)
endif()
if(TARGET FFMPEG::FFMPEG)
  set(FFMPEG_FOUND TRUE)
  return()
endif()

# 2) pkg-config 回退。版本约束对应 FFmpeg 5.0+（design D6：libavformat >= 59）。
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(FFMPEG_PC QUIET IMPORTED_TARGET
    "libavformat>=59.0.0"
    "libavcodec>=59.0.0"
    "libavutil>=57.0.0"
    "libswresample>=4.0.0")
endif()

include(FindPackageHandleStandardArgs)

if(FFMPEG_PC_FOUND)
  find_package_handle_standard_args(FFMPEG REQUIRED_VARS FFMPEG_PC_FOUND)
  if(FFMPEG_FOUND)
    add_library(FFMPEG::FFMPEG INTERFACE IMPORTED)
    target_link_libraries(FFMPEG::FFMPEG INTERFACE PkgConfig::FFMPEG_PC)
    set(FFMPEG_INCLUDE_DIRS "${FFMPEG_PC_INCLUDE_DIRS}")
    set(FFMPEG_LIBRARIES "${FFMPEG_PC_LINK_LIBRARIES}")
    set(FFMPEG_VERSION "${FFMPEG_PC_libavformat_VERSION}")
    mark_as_advanced(FFMPEG_INCLUDE_DIRS FFMPEG_LIBRARIES)
  endif()
  return()
endif()

# 3) 直接头文件 + 导入库回退（适配 Windows MSVC + vcpkg 等无 pkg-config / 无 FFmpegConfig.cmake 环境）。
set(_ffmpeg_hints "")
if(FFMPEG_ROOT)
  list(APPEND _ffmpeg_hints "${FFMPEG_ROOT}")
endif()
if(DEFINED ENV{FFMPEG_ROOT} AND NOT "$ENV{FFMPEG_ROOT}" STREQUAL "")
  list(APPEND _ffmpeg_hints "$ENV{FFMPEG_ROOT}")
endif()

find_path(FFMPEG_INCLUDE_DIR
  NAMES libavformat/avformat.h
  HINTS ${_ffmpeg_hints}
  PATH_SUFFIXES include
)
find_library(FFMPEG_AVFORMAT_LIBRARY
  NAMES avformat libavformat
  HINTS ${_ffmpeg_hints}
  PATH_SUFFIXES lib
)
find_library(FFMPEG_AVCODEC_LIBRARY
  NAMES avcodec libavcodec
  HINTS ${_ffmpeg_hints}
  PATH_SUFFIXES lib
)
find_library(FFMPEG_AVUTIL_LIBRARY
  NAMES avutil libavutil
  HINTS ${_ffmpeg_hints}
  PATH_SUFFIXES lib
)
find_library(FFMPEG_SWRESAMPLE_LIBRARY
  NAMES swresample libswresample
  HINTS ${_ffmpeg_hints}
  PATH_SUFFIXES lib
)

set(_ffmpeg_version_ok FALSE)
set(_ffmpeg_detected_version "")
if(FFMPEG_INCLUDE_DIR)
  set(_avformat_ver_header "")
  if(EXISTS "${FFMPEG_INCLUDE_DIR}/libavformat/version_major.h")
    set(_avformat_ver_header "${FFMPEG_INCLUDE_DIR}/libavformat/version_major.h")
  elseif(EXISTS "${FFMPEG_INCLUDE_DIR}/libavformat/version.h")
    set(_avformat_ver_header "${FFMPEG_INCLUDE_DIR}/libavformat/version.h")
  endif()
  if(_avformat_ver_header)
    file(STRINGS "${_avformat_ver_header}" _avformat_major_line
      REGEX "^#define[ \t]+LIBAVFORMAT_VERSION_MAJOR[ \t]+[0-9]+")
    if(_avformat_major_line MATCHES "LIBAVFORMAT_VERSION_MAJOR[ \t]+([0-9]+)")
      set(_avformat_major "${CMAKE_MATCH_1}")
      set(_ffmpeg_detected_version "${_avformat_major}")
      if(_avformat_major GREATER_EQUAL 59)
        set(_ffmpeg_version_ok TRUE)
      endif()
    endif()
  endif()
endif()

if(_ffmpeg_version_ok)
  find_package_handle_standard_args(FFMPEG
    REQUIRED_VARS
      FFMPEG_INCLUDE_DIR
      FFMPEG_AVFORMAT_LIBRARY
      FFMPEG_AVCODEC_LIBRARY
      FFMPEG_AVUTIL_LIBRARY
      FFMPEG_SWRESAMPLE_LIBRARY
    VERSION_VAR _ffmpeg_detected_version
  )
else()
  set(FFMPEG_FOUND FALSE)
endif()

if(FFMPEG_FOUND)
  set(FFMPEG_INCLUDE_DIRS "${FFMPEG_INCLUDE_DIR}")
  set(FFMPEG_LIBRARIES
    "${FFMPEG_AVFORMAT_LIBRARY}"
    "${FFMPEG_AVCODEC_LIBRARY}"
    "${FFMPEG_AVUTIL_LIBRARY}"
    "${FFMPEG_SWRESAMPLE_LIBRARY}"
  )
  set(FFMPEG_VERSION "${_ffmpeg_detected_version}")
  add_library(FFMPEG::FFMPEG INTERFACE IMPORTED)
  set_target_properties(FFMPEG::FFMPEG PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIRS}"
    INTERFACE_LINK_LIBRARIES "${FFMPEG_LIBRARIES}"
  )
  mark_as_advanced(
    FFMPEG_INCLUDE_DIR
    FFMPEG_AVFORMAT_LIBRARY
    FFMPEG_AVCODEC_LIBRARY
    FFMPEG_AVUTIL_LIBRARY
    FFMPEG_SWRESAMPLE_LIBRARY
    FFMPEG_INCLUDE_DIRS
    FFMPEG_LIBRARIES
  )
endif()
