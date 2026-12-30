# Vendored FreeType 2.14.3 (strictly elected under FreeType License [FTL], NOT GPLv2).
# Trimmed static build: TrueType/OpenType/CFF/SFNT + smooth/raster1/SDF renderers + internal ftgzip.
# Zero external zlib/bzip2/brotli/libpng/HarfBuzz dependencies.

add_library(yacut_freetype STATIC
  src/base/ftbase.c
  src/base/ftbbox.c
  src/base/ftbitmap.c
  src/base/ftdebug.c
  src/base/ftfstype.c
  src/base/ftglyph.c
  src/base/ftinit.c
  src/base/ftmm.c
  src/base/ftstroke.c
  src/base/ftsynth.c
  src/base/ftsystem.c
  src/base/fttype1.c
  src/autofit/autofit.c
  src/cff/cff.c
  src/gzip/ftgzip.c
  src/psaux/psaux.c
  src/pshinter/pshinter.c
  src/psnames/psnames.c
  src/raster/raster.c
  src/sdf/sdf.c
  src/sfnt/sfnt.c
  src/smooth/smooth.c
  src/truetype/truetype.c
)

# Custom config/ precedes include/ so our trimmed ftmodule.h & ftoption.h take effect
# for both library compilation and downstream callers.
target_include_directories(yacut_freetype SYSTEM PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/config>"
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)

target_compile_definitions(yacut_freetype
  PUBLIC
    FT_PUBLIC_FUNCTION_ATTRIBUTE=
  PRIVATE
    FT2_BUILD_LIBRARY
)

set_target_properties(yacut_freetype PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(UNIX AND NOT APPLE)
  target_link_libraries(yacut_freetype PUBLIC m)
endif()

if(MSVC)
  target_compile_options(yacut_freetype PRIVATE /W0)
else()
  target_compile_options(yacut_freetype PRIVATE -w)
endif()
