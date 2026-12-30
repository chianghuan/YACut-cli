# 2D 矢量与画布核心隔离层（yacut_vector / yacut::vector）：
# - 对外公开头文件 100% Pimpl 隔离，严禁暴露任何 <Sk*.h> 或第三方图形头文件；
# - 封装 SVG <style> 属性内联预展开器、SkSVGDOM、Skottie、COLRv0/v1 彩色字形光栅化与 SkPicture 绘制载荷。

add_library(yacut_vector STATIC
  svg_style_inliner.cpp
  svg_document.cpp
  lottie_animation.cpp
  colr_glyph.cpp
  vector_path.cpp
  vector_shader.cpp
  vector_text.cpp
  vector_scene.cpp
)

add_library(yacut::vector ALIAS yacut_vector)

target_include_directories(yacut_vector PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)

target_link_libraries(yacut_vector
  PUBLIC
    yacut::core
    yacut::hal
  PRIVATE
    yacut_skia
    yacut_freetype
)

yacut_set_project_options(yacut_vector)
