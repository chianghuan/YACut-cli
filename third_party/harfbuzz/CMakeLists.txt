# Vendored HarfBuzz 15.2.0 (Old MIT License) static amalgamation build.
# Compiled with FreeType backend only; zero GLib/GObject/Graphite2/Cairo/ICU dependencies.

add_library(yacut_harfbuzz STATIC
  src/harfbuzz.cc
)

target_include_directories(yacut_harfbuzz SYSTEM PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
)

target_compile_definitions(yacut_harfbuzz
  PUBLIC
    HB_EXTERN=
  PRIVATE
    HAVE_FREETYPE
    HB_NO_PRAGMA_GCC_DIAGNOSTIC_ERROR
)

if(WIN32)
  target_compile_definitions(yacut_harfbuzz PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

target_link_libraries(yacut_harfbuzz PRIVATE yacut_freetype)

set_target_properties(yacut_harfbuzz PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(UNIX AND NOT APPLE AND NOT ANDROID)
  target_link_libraries(yacut_harfbuzz PRIVATE m)
endif()

if(MSVC)
  target_compile_options(yacut_harfbuzz PRIVATE /W0 /bigobj)
else()
  target_compile_options(yacut_harfbuzz PRIVATE -w)
  if(MINGW)
    target_compile_options(yacut_harfbuzz PRIVATE -Wa,-mbig-obj)
  endif()
endif()

# MSVC ASan requires consistent STL annotation flags across all C++ targets in the binary.
if(COMMAND yacut_apply_sanitizers)
  yacut_apply_sanitizers(yacut_harfbuzz)
endif()
