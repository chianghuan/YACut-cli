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
find_package_handle_standard_args(FFMPEG REQUIRED_VARS FFMPEG_PC_FOUND)

if(FFMPEG_FOUND)
  add_library(FFMPEG::FFMPEG INTERFACE IMPORTED)
  target_link_libraries(FFMPEG::FFMPEG INTERFACE PkgConfig::FFMPEG_PC)
  set(FFMPEG_INCLUDE_DIRS "${FFMPEG_PC_INCLUDE_DIRS}")
  set(FFMPEG_LIBRARIES "${FFMPEG_PC_LINK_LIBRARIES}")
  set(FFMPEG_VERSION "${FFMPEG_PC_libavformat_VERSION}")
  mark_as_advanced(FFMPEG_INCLUDE_DIRS FFMPEG_LIBRARIES)
endif()
