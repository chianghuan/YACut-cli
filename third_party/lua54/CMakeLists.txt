# Vendored official Lua 5.4.7 (MIT License) pure C99 library for sandboxed .yafx effect scripts.
# Excludes standalone CLI sources (lua.c, luac.c, onelua.c) and intentionally omits OS/IO/package/
# debug/coroutine library compilation (liolib.c, loslib.c, loadlib.c, ldblib.c, lcorolib.c, linit.c)
# for defense-in-depth sandboxing and iOS/mobile compatibility (no system()/popen()/dlopen()).

add_library(yacut_lua54 STATIC
  src/lapi.c
  src/lauxlib.c
  src/lbaselib.c
  src/lcode.c
  src/lctype.c
  src/ldebug.c
  src/ldo.c
  src/ldump.c
  src/lfunc.c
  src/lgc.c
  src/llex.c
  src/lmathlib.c
  src/lmem.c
  src/lobject.c
  src/lopcodes.c
  src/lparser.c
  src/lstate.c
  src/lstring.c
  src/lstrlib.c
  src/ltable.c
  src/ltablib.c
  src/ltm.c
  src/lundump.c
  src/lvm.c
  src/lzio.c
)

target_include_directories(yacut_lua54 SYSTEM PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
)

set_target_properties(yacut_lua54 PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(UNIX AND NOT APPLE)
  target_link_libraries(yacut_lua54 PUBLIC m)
endif()

if(MSVC)
  target_compile_options(yacut_lua54 PRIVATE /W0)
else()
  target_compile_options(yacut_lua54 PRIVATE -w)
endif()
