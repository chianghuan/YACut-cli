# Prebuilt trimmed Google Skia static library wrapper (yacut_skia / yacut::skia).
#
# Resolution order:
#   1. -DYACUT_SKIA_ROOT=<dir> (or environment variable YACUT_SKIA_ROOT)
#   2. third_party/skia/prebuilt/<triplet>/ auto-detected for current target OS/arch

set(_yacut_skia_arch_raw "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
  list(LENGTH CMAKE_OSX_ARCHITECTURES _yacut_osx_arch_count)
  if(_yacut_osx_arch_count EQUAL 1)
    list(GET CMAKE_OSX_ARCHITECTURES 0 _yacut_skia_arch_raw)
  endif()
endif()
string(TOLOWER "${_yacut_skia_arch_raw}" _yacut_skia_arch_lower)
if(_yacut_skia_arch_lower MATCHES "^(x86_64|amd64)$")
  set(_yacut_skia_arch "x86_64")
elseif(_yacut_skia_arch_lower MATCHES "^(arm64|aarch64)$")
  set(_yacut_skia_arch "arm64")
else()
  set(_yacut_skia_arch "${_yacut_skia_arch_lower}")
endif()

if(WIN32)
  set(_yacut_skia_triplet "windows-${_yacut_skia_arch}")
  set(_yacut_skia_lib_name "yacut_skia.lib")
elseif(APPLE AND IOS)
  if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator" OR CMAKE_VS_PLATFORM_NAME STREQUAL "iphonesimulator")
    set(_yacut_skia_triplet "ios-sim-${_yacut_skia_arch}")
  else()
    set(_yacut_skia_triplet "ios-${_yacut_skia_arch}")
  endif()
  set(_yacut_skia_lib_name "libyacut_skia.a")
elseif(APPLE)
  set(_yacut_skia_triplet "macos-${_yacut_skia_arch}")
  set(_yacut_skia_lib_name "libyacut_skia.a")
elseif(ANDROID)
  set(_yacut_skia_abi "${ANDROID_ABI}")
  if(NOT _yacut_skia_abi)
    set(_yacut_skia_abi "arm64-v8a")
  endif()
  set(_yacut_skia_triplet "android-${_yacut_skia_abi}")
  set(_yacut_skia_lib_name "libyacut_skia.a")
elseif(OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  set(_yacut_skia_triplet "ohos-arm64-v8a")
  set(_yacut_skia_lib_name "libyacut_skia.a")
elseif(UNIX)
  set(_yacut_skia_triplet "linux-${_yacut_skia_arch}")
  set(_yacut_skia_lib_name "libyacut_skia.a")
else()
  message(FATAL_ERROR "Unsupported target platform for YACut Skia prebuilt: ${CMAKE_SYSTEM_NAME}")
endif()

set(_yacut_skia_default_root "${CMAKE_CURRENT_SOURCE_DIR}/prebuilt/${_yacut_skia_triplet}")
if(DEFINED ENV{YACUT_SKIA_ROOT} AND NOT "$ENV{YACUT_SKIA_ROOT}" STREQUAL "" AND NOT YACUT_SKIA_ROOT)
  set(_yacut_skia_default_root "$ENV{YACUT_SKIA_ROOT}")
endif()

set(YACUT_SKIA_ROOT "${_yacut_skia_default_root}" CACHE PATH
    "Path to prebuilt trimmed Skia directory containing include/ and lib/${_yacut_skia_lib_name}")

set(YACUT_SKIA_INCLUDE_DIR "${YACUT_SKIA_ROOT}/include")
set(YACUT_SKIA_LIBRARY "${YACUT_SKIA_ROOT}/lib/${_yacut_skia_lib_name}")

if(NOT EXISTS "${YACUT_SKIA_LIBRARY}" OR NOT IS_DIRECTORY "${YACUT_SKIA_INCLUDE_DIR}")
  message(FATAL_ERROR
    "Prebuilt trimmed Skia archive not found for triplet '${_yacut_skia_triplet}'.\n"
    "  Expected library : ${YACUT_SKIA_LIBRARY}\n"
    "  Expected headers : ${YACUT_SKIA_INCLUDE_DIR}\n"
    "Build locally or fetch the prebuilt package before configuring CMake:\n"
    "  python3 scripts/skia/build_skia.py --triplet ${_yacut_skia_triplet}\n"
    "  # or: python3 scripts/skia/fetch_skia.py --triplet ${_yacut_skia_triplet}\n"
    "  # or override via: -DYACUT_SKIA_ROOT=/path/to/skia-prebuilt")
endif()

message(STATUS "Found prebuilt Skia (${_yacut_skia_triplet}): ${YACUT_SKIA_LIBRARY}")

add_library(yacut_skia INTERFACE)
add_library(yacut::skia ALIAS yacut_skia)

target_include_directories(yacut_skia SYSTEM INTERFACE
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/shim>"
  "$<BUILD_INTERFACE:${YACUT_SKIA_INCLUDE_DIR}>"
  "$<BUILD_INTERFACE:${YACUT_SKIA_INCLUDE_DIR}/include>"
)

target_compile_definitions(yacut_skia INTERFACE
  "$<BUILD_INTERFACE:SK_RELEASE>"
  "$<BUILD_INTERFACE:SK_GANESH>"
  "$<BUILD_INTERFACE:SK_ENABLE_SVG>"
  "$<BUILD_INTERFACE:SK_ENABLE_SKOTTIE>"
  "$<BUILD_INTERFACE:SK_DISABLE_TRACING>"
)
if(APPLE)
  target_compile_definitions(yacut_skia INTERFACE "$<BUILD_INTERFACE:SK_METAL>")
else()
  target_compile_definitions(yacut_skia INTERFACE "$<BUILD_INTERFACE:SK_VULKAN>")
endif()

if(APPLE)
  target_link_libraries(yacut_skia INTERFACE
    "$<BUILD_INTERFACE:-Wl,-load_hidden,${YACUT_SKIA_LIBRARY}>"
    "$<INSTALL_INTERFACE:-Wl,-load_hidden,$<INSTALL_PREFIX>/lib/yacut_internal/${_yacut_skia_lib_name}>"
  )
  target_link_libraries(yacut_skia INTERFACE
    "-framework CoreFoundation"
    "-framework CoreGraphics"
    "-framework CoreText"
    "-framework ImageIO"
    "-framework Foundation"
    "-framework Metal"
    z
  )
  if(NOT IOS)
    target_link_libraries(yacut_skia INTERFACE "-framework ApplicationServices")
  endif()
else()
  add_library(yacut_skia_prebuilt STATIC IMPORTED GLOBAL)
  set_target_properties(yacut_skia_prebuilt PROPERTIES
    IMPORTED_LOCATION "${YACUT_SKIA_LIBRARY}"
  )
  if(WIN32)
    set(_yacut_skia_sys_deps dwrite gdi32 ole32 user32 fontsub)
  elseif(ANDROID)
    set(_yacut_skia_sys_deps yacut_freetype z log android)
  elseif(OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")
    set(_yacut_skia_sys_deps yacut_freetype z)
  elseif(UNIX)
    set(_yacut_skia_sys_deps yacut_freetype z pthread ${CMAKE_DL_LIBS})
  endif()
  # 将 yacut_freetype 等下游依赖挂在 IMPORTED STATIC 目标上，确保 GNU ld 单遍链接时
  # libyacut_freetype.a 始终排在 libyacut_skia.a 之后，避免 SkFontHost_FreeType 未定义符号。
  target_link_libraries(yacut_skia_prebuilt INTERFACE ${_yacut_skia_sys_deps})

  target_link_libraries(yacut_skia INTERFACE
    "$<BUILD_INTERFACE:yacut_skia_prebuilt>"
    "$<INSTALL_INTERFACE:$<INSTALL_PREFIX>/lib/yacut_internal/${_yacut_skia_lib_name}>"
    "$<INSTALL_INTERFACE:${_yacut_skia_sys_deps}>"
  )
  if(UNIX)
    # 必须走 target_link_libraries 而非 target_link_options：静态子库以 PRIVATE 链接 yacut_skia 时
    # CMake $<LINK_ONLY:...> 会丢弃 INTERFACE_LINK_OPTIONS，放在此处才能透传至 libyacut.so。
    target_link_libraries(yacut_skia INTERFACE
      "-Wl,--exclude-libs,${_yacut_skia_lib_name}"
    )
  endif()
endif()

if(NOT YACUT_BUILD_SHARED)
  install(FILES "${YACUT_SKIA_LIBRARY}"
    DESTINATION lib/yacut_internal
  )
endif()
