# 编辑器层：草稿 -> 播放器门面（design D1）。
#
# 依赖 core、hal 与 pipeline，并独占 ffmpeg 读取/解码资源；core 保持无 ffmpeg。
# 未找到 FFmpeg 时整体跳过，与 ffmpeg 子树保持一致。

if(NOT YACUT_FFMPEG_FOUND)
  message(WARNING "FFmpeg 未找到：跳过 yacut_editor，草稿播放能力不可用。")
  return()
endif()

add_library(yacut_editor STATIC
  audio_pipeline.cpp
  bgra_utils.cpp
  clip_decode_session.cpp
  draft_audio_analyze.cpp
  editor.cpp
  editor_bounds.cpp
  editor_pipeline.cpp
  effect_gpu_cache.cpp
  epoch_barrier.cpp
  export_checkpoint.cpp
  export_remux.cpp
  export_subtitle.cpp
  export_wav.cpp
  exporter.cpp
  grab_common.cpp
  grabber.cpp
  media_audio_analyze.cpp
  media_extract.cpp
  media_grabber.cpp
  media_grabber_planner.cpp
  media_probe.cpp
  media_scene_analyze.cpp
  ops/clip_decode_op.cpp
  ops/color_normalize_op.cpp
  ops/compositor_op.cpp
  ops/effect_op.cpp
  ops/generator_op.cpp
  ops/image_load_op.cpp
  ops/mask_apply_op.cpp
  ops/op_context.cpp
  ops/text_render_op.cpp
  ops/transition_op.cpp
  player.cpp
  player_audio.cpp
  player_scrub.cpp
  player_session.cpp
  player_state.cpp
  presets.cpp
  render_node_evaluator.cpp
  subtitle_overlay_renderer.cpp
  text_style_bridge.cpp
  video_pipeline.cpp
)

add_library(yacut::editor ALIAS yacut_editor)

target_include_directories(yacut_editor PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
# vendored nlohmann/json 仅供 export_checkpoint.cpp 内部序列化，按 SYSTEM PRIVATE 引入，零第三方头泄漏。
target_include_directories(yacut_editor SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
target_compile_features(yacut_editor PUBLIC cxx_std_20)
target_link_libraries(yacut_editor
  PUBLIC yacut::core yacut::hal yacut::pipeline yacut::effect yacut::text
  PRIVATE yacut::ffmpeg yacut::platform_common yacut::vector)
yacut_set_project_options(yacut_editor)
