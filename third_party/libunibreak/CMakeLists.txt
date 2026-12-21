# Vendored libunibreak 8.0.1 (Zlib License) pure C99 Unicode line/word/grapheme breaking library.

add_library(yacut_libunibreak STATIC
  src/unibreakbase.c
  src/unibreakdef.c
  src/linebreak.c
  src/linebreakdata.c
  src/linebreakdef.c
  src/wordbreak.c
  src/graphemebreak.c
  src/emojidef.c
  src/eastasianwidthdef.c
)

target_include_directories(yacut_libunibreak SYSTEM PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
)

set_target_properties(yacut_libunibreak PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(MSVC)
  target_compile_options(yacut_libunibreak PRIVATE /W0)
else()
  target_compile_options(yacut_libunibreak PRIVATE -w)
endif()
