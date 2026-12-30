# Vendored SheenBidi v3.1.0 (Apache-2.0 License) pure C99 Unicode BiDi (UAX #9) library.

add_library(yacut_sheenbidi STATIC
  Source/SheenBidi.c
)

target_include_directories(yacut_sheenbidi
  SYSTEM PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Headers>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source"
)

target_compile_definitions(yacut_sheenbidi
  PUBLIC
    SB_PUBLIC=
  PRIVATE
    SB_CONFIG_UNITY
)

set_target_properties(yacut_sheenbidi PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(MSVC)
  target_compile_options(yacut_sheenbidi PRIVATE /W0)
else()
  target_compile_options(yacut_sheenbidi PRIVATE -w)
endif()
