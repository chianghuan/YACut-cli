# Vendored MIT static build of PlutoVG + LunaSVG v3.5.0 for cross-platform SVG rasterization.

add_library(yacut_plutovg STATIC
  ../plutovg/source/plutovg-blend.c
  ../plutovg/source/plutovg-canvas.c
  ../plutovg/source/plutovg-font.c
  ../plutovg/source/plutovg-ft-math.c
  ../plutovg/source/plutovg-ft-raster.c
  ../plutovg/source/plutovg-ft-stroker.c
  ../plutovg/source/plutovg-matrix.c
  ../plutovg/source/plutovg-paint.c
  ../plutovg/source/plutovg-path.c
  ../plutovg/source/plutovg-rasterize.c
  ../plutovg/source/plutovg-surface.c
)
target_include_directories(yacut_plutovg
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/../plutovg/include"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../plutovg/source"
)
target_compile_definitions(yacut_plutovg
  PUBLIC PLUTOVG_BUILD_STATIC
  PRIVATE PLUTOVG_BUILD
)
set_target_properties(yacut_plutovg PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)
if(UNIX AND NOT APPLE)
  target_link_libraries(yacut_plutovg PRIVATE m)
endif()
if(MSVC)
  target_compile_options(yacut_plutovg PRIVATE /W0)
else()
  target_compile_options(yacut_plutovg PRIVATE -w)
endif()

add_library(yacut_lunasvg STATIC
  source/graphics.cpp
  source/lunasvg.cpp
  source/svgelement.cpp
  source/svggeometryelement.cpp
  source/svglayoutstate.cpp
  source/svgpaintelement.cpp
  source/svgparser.cpp
  source/svgproperty.cpp
  source/svgrenderstate.cpp
  source/svgtextelement.cpp
)
target_include_directories(yacut_lunasvg
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/source"
)
target_compile_definitions(yacut_lunasvg
  PUBLIC LUNASVG_BUILD_STATIC
  PRIVATE LUNASVG_BUILD
)
target_link_libraries(yacut_lunasvg PRIVATE yacut_plutovg)
set_target_properties(yacut_lunasvg PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)
if(MSVC)
  target_compile_options(yacut_lunasvg PRIVATE /W0)
else()
  target_compile_options(yacut_lunasvg PRIVATE -w)
endif()
