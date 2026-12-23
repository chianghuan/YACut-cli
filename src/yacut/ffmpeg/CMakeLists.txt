# FFmpeg 容器与软解码子树。
#
# 本目录是项目中唯一允许 #include <libav*> 并链接 av* / swresample 的位置。
# 许可证约束：只允许动态链接（LGPL），禁止 swscale 与 GPL 组件。
# 未找到 FFmpeg 时整体跳过本目标并告警，其余模块照常构建。

find_package(FFMPEG QUIET)

if(NOT FFMPEG_FOUND)
  if(YACUT_REQUIRE_FFMPEG)
    message(FATAL_ERROR
      "YACUT_REQUIRE_FFMPEG=ON，但未找到 FFmpeg（需要 libavformat>=59 / libavcodec>=59 / libavutil>=57 / libswresample>=4）。"
      "请通过 CMAKE_PREFIX_PATH / FFMPEG_ROOT / FFMPEG_DIR 或 pkg-config 提供 FFmpeg。")
  endif()
  message(WARNING
    "FFmpeg 未找到（需要 libavformat>=59 / libavcodec>=59 / libavutil>=57 / libswresample>=4）："
    "跳过 yacut_ffmpeg，容器读写与软解码不可用。")
  set(YACUT_FFMPEG_FOUND OFF CACHE INTERNAL "FFmpeg 容器层是否可用")
  return()
endif()

set(YACUT_FFMPEG_FOUND ON CACHE INTERNAL "FFmpeg 容器层是否可用")
# 测试需要直接构造原生包来验证所有权语义，这里把 FFmpeg 头目录显式导出给测试目标。
set(YACUT_FFMPEG_INCLUDE_DIRS "${FFMPEG_INCLUDE_DIRS}" CACHE INTERNAL "FFmpeg 头文件目录")

add_library(yacut_ffmpeg STATIC
  animated_webp.cpp
  audio_encoder.cpp
  d3d11va_video_decoder.cpp
  display_orientation.cpp
  encoded_packet.cpp
  file_probe.cpp
  hw_video_encoder.cpp
  linux_hw_video_decoder.cpp
  media_stream_reader.cpp
  muxer.cpp
  parameter_sets.cpp
  sample_converter.cpp
  soft_audio_decoder.cpp
  soft_frame_normalizer.cpp
  soft_image_decoder.cpp
  soft_image_encoder.cpp
  soft_video_decoder.cpp
  soft_video_encoder.cpp
  time_base.cpp
  timestamp_unwrapper.cpp
  video_decoder_common.cpp
  video_encoder_common.cpp
)
add_library(yacut::ffmpeg ALIAS yacut_ffmpeg)

target_include_directories(yacut_ffmpeg PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
# FFMPEG::FFMPEG 是导入目标，其头目录按 SYSTEM 处理，避免第三方头告警触发 -Werror。
target_link_libraries(yacut_ffmpeg
  PUBLIC yacut::core yacut::hal
  PRIVATE FFMPEG::FFMPEG)
if(WIN32)
  target_link_libraries(yacut_ffmpeg PRIVATE d3d11)
endif()
if(YACUT_BUILD_TESTS)
  target_compile_definitions(yacut_ffmpeg PUBLIC $<BUILD_INTERFACE:YACUT_AUDIO_ENCODER_TESTING=1>)
endif()
yacut_set_project_options(yacut_ffmpeg)
