# 具体管线实现层：把 core 运行时原语与 hal 编解码接口装配起来。
#
# 本层依赖 core + hal，反过来 hal 与 core 都不得依赖本层：
#   - core     平台无关运行时（RenderPlan / execute_render_plan / run_on / RequestContext / 时间线）
#   - hal      纯虚接口与描述结构（IVideoDecoder、EncodedPacket 等）
#   - pipeline 连接二者的具体解码/重排/会话管理/导出编码实现
#
# 主要组件：
#   scrub_planner        拖动解码策略（不依赖 hal）
#   packet_prefetch      容器读的异步预读缓存（IO 与解码并行）
#   clip_demuxer         容器解复用（只依赖 hal 的包抽象）
#   frame_reorder        解码产物按 pts 呈现重排
#   clip_decoder         无 Stage 壳的视频片段解码器（基于 run_on，实例持久复用、flush、失败映射）
#   clip_session_manager 按 ClipId 的 5 态解码会话生命周期管理器
#   svg_image_decoder    内置跨平台 SVG 矢量图片解码器（Skia，实现 hal::IImageDecoder）
#   lottie_decoder       内置跨平台 Lottie 矢量动画/静帧解码器（Skia Skottie，实现 hal::IImageDecoder + 逐帧光栅化）

add_library(yacut_pipeline STATIC
  scrub_planner.cpp
  packet_prefetch.cpp
  clip_demuxer.cpp
  frame_reorder.cpp
  clip_decoder.cpp
  clip_session_manager.cpp
  video_frame.cpp
  svg_image_decoder.cpp
  lottie_decoder.cpp
)

add_library(yacut::pipeline ALIAS yacut_pipeline)

target_include_directories(yacut_pipeline PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_compile_features(yacut_pipeline PUBLIC cxx_std_20)
target_link_libraries(yacut_pipeline
  PUBLIC yacut::core yacut::hal
  PRIVATE yacut_vector)

yacut_set_project_options(yacut_pipeline)
