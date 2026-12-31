# Apple 平台共享后端（macOS / iOS 复用：VideoToolbox 硬解、AudioToolbox 音频编解码、ImageIO 编解码、Metal GPU 渲染）。
# 仅本目录允许包含 VideoToolbox / AudioToolbox / CoreAudio / CoreMedia / CoreVideo / Metal 头文件。

add_library(yacut_platform_apple STATIC
  videotoolbox_decoder.cpp
  videotoolbox_encoder.cpp
  audiotoolbox_audio_decoder.cpp
  audiotoolbox_audio_encoder.cpp
  imageio_image_decoder.cpp
  imageio_image_encoder.cpp
  metal_gpu_context.mm
  metal_renderer.mm
  metal_color_convert_renderer.mm
  metal_color_grade_renderer.mm
  metal_clahe_renderer.mm
  metal_compositor_renderer.mm
  metal_custom_shader_renderer.mm
  metal_layer_presenter.mm
  apple_backends.cpp
  metal_mask_renderer.mm
  metal_vector_renderer.mm
)

add_library(yacut::platform_apple ALIAS yacut_platform_apple)

set_target_properties(yacut_platform_apple PROPERTIES
  OBJCXX_STANDARD 20
  OBJCXX_STANDARD_REQUIRED ON
  OBJCXX_EXTENSIONS OFF
)

set_source_files_properties(
  metal_gpu_context.mm
  metal_renderer.mm
  metal_color_convert_renderer.mm
  metal_color_grade_renderer.mm
  metal_clahe_renderer.mm
  metal_compositor_renderer.mm
  metal_custom_shader_renderer.mm
  metal_layer_presenter.mm
  metal_mask_renderer.mm
  metal_vector_renderer.mm
  PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
)

target_include_directories(yacut_platform_apple PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_link_libraries(yacut_platform_apple
  PUBLIC yacut::core yacut::hal
  PRIVATE
    "-framework VideoToolbox"
    "-framework AudioToolbox"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework CoreFoundation"
    "-framework ImageIO"
    "-framework CoreGraphics"
    "-framework Foundation"
    "-framework Metal"
    "-framework QuartzCore"
)
if(NOT IOS)
  target_link_libraries(yacut_platform_apple PRIVATE "-framework CoreAudio")
endif()
target_link_libraries(yacut_platform_apple PRIVATE yacut_vector yacut_skia)
yacut_set_project_options(yacut_platform_apple)
