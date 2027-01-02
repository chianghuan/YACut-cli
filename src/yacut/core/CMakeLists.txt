# 按目标 CPU 架构隔离 SIMD 像素内核编译单元：
#   - ARM64（macOS/iOS/Android/Linux/Win-ARM64）：编译 pixel_kernels_neon.cpp
#   - x86_64（Windows MSVC/Clang、Linux、macOS-x64）：仅对 pixel_kernels_avx2.cpp 启用 AVX2 编译选项
#   - 其余架构或运行期无 AVX2：自动回落 pixel_kernels_scalar.cpp
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" yacut_arch)
set(yacut_simd_sources
  simd/pixel_kernels_dispatch.cpp
  simd/pixel_kernels_scalar.cpp
)
set(yacut_simd_arch_define "")
if(yacut_arch MATCHES "^(arm64|aarch64)$")
  list(APPEND yacut_simd_sources simd/pixel_kernels_neon.cpp)
  set(yacut_simd_arch_define YACUT_PIXEL_KERNELS_ARCH_NEON=1)
elseif(yacut_arch MATCHES "^(x86_64|amd64)$")
  list(APPEND yacut_simd_sources simd/pixel_kernels_avx2.cpp)
  set(yacut_simd_arch_define YACUT_PIXEL_KERNELS_ARCH_AVX2=1)
  if(MSVC)
    set_source_files_properties(simd/pixel_kernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
  else()
    set_source_files_properties(simd/pixel_kernels_avx2.cpp PROPERTIES COMPILE_OPTIONS "-mavx2")
  endif()
endif()

add_library(yacut_core STATIC
  animation/anim_track.cpp
  backend/backend_registry.cpp
  coroutine/frame_allocator.cpp
  dsp/beat_detector.cpp
  dsp/loudness.cpp
  dsp/time_stretcher.cpp
  ../draft/draft_anim_codec.cpp
  ../draft/draft_compiler.cpp
  ../draft/draft_history.cpp
  ../draft/draft_json_codec.cpp
  ../draft/draft_json_text.cpp
  ../draft/draft_json_text_rich.cpp
  ../draft/draft_path.cpp
  ../draft/draft_validator.cpp
  ../draft/draft_validator_anim.cpp
  ../draft/draft_validator_params.cpp
  ../draft/draft_validator_font.cpp
  ../draft/draft_validator_text.cpp
  ../draft/draft_validator_tracks.cpp
  executor/local_serial_queue.cpp
  executor/serial_executor.cpp
  executor/thread_pool_executor.cpp
  executor/timer_executor.cpp
  runtime/audio_media_clock.cpp
  runtime/audio_mixer.cpp
  runtime/audio_request.cpp
  runtime/audio_sink.cpp
  runtime/buffer_pool.cpp
  runtime/epoch_source.cpp
  runtime/export_sink.cpp
  runtime/preview_sink.cpp
  runtime/render_plan.cpp
  runtime/render_plan_cache.cpp
  runtime/render_plan_executor.cpp
  runtime/keyframe_index.cpp
  runtime/media_clock.cpp
  runtime/playback_clock.cpp
  runtime/spsc_audio_ring.cpp
  runtime/token_admission.cpp
  runtime/token_pump.cpp
  runtime/transport.cpp
  timeline/timeline.cpp
  timeline/frame_table.cpp
  timeline/frame_cursor.cpp
  trace/trace.cpp
  trace/metrics.cpp
  platform/atomic_file.cpp
  color_analysis.cpp
  color_shot_match.cpp
  color_management.cpp
  cube_lut.cpp
  icc_profile.cpp
  layer_geometry.cpp
  present_geometry.cpp
  language.cpp
  version.cpp
  ${yacut_simd_sources}
)

if(yacut_simd_arch_define)
  set_source_files_properties(simd/pixel_kernels_dispatch.cpp PROPERTIES
      COMPILE_DEFINITIONS "${yacut_simd_arch_define}")
endif()

# Signalsmith Stretch 内部 STFT/FFT 在 Debug 下未优化会慢 ~10x，非 MSVC 下强制 -O2；
# MSVC Debug 默认带 /RTC1 与 /O2 冲突，故仅对非 MSVC 开启。
if(NOT MSVC)
  set_source_files_properties(dsp/time_stretcher.cpp PROPERTIES
      COMPILE_OPTIONS "$<$<OR:$<CONFIG:Debug>,$<CONFIG:>>:-O2>")
endif()

if(WIN32)
  target_sources(yacut_core PRIVATE
    executor/platform/thread_name_windows.cpp
    platform/atomic_file_windows.cpp
  )
elseif(APPLE)
  target_sources(yacut_core PRIVATE
    executor/platform/thread_name_apple.cpp
    platform/atomic_file_posix.cpp
  )
elseif(UNIX)
  target_sources(yacut_core PRIVATE
    executor/platform/thread_name_linux.cpp
    platform/atomic_file_posix.cpp
  )
else()
  target_sources(yacut_core PRIVATE
    executor/platform/thread_name_stub.cpp
    platform/atomic_file_posix.cpp
  )
endif()

add_library(yacut::core ALIAS yacut_core)

target_include_directories(yacut_core PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/generated>
)
# vendored 单头按 SYSTEM 包含，避免第三方告警触发 -Werror / /WX。
target_include_directories(yacut_core SYSTEM PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party
  ${PROJECT_SOURCE_DIR}/third_party/signalsmith
)

# 桌面端可选接入 BSD-3 OpenColorIO v2（移动端 iOS / Android 强制跳过，保持零重依赖）。
# 特性宏统一由生成的 yacut/config.hpp 提供，避免各 target 重复定义或分歧。
set(YACUT_OCIO_ENABLED OFF CACHE INTERNAL "OpenColorIO v2 是否可用")
if(YACUT_ENABLE_OCIO AND NOT IOS AND NOT ANDROID)
  find_package(OpenColorIO CONFIG QUIET)
  # Debian/Ubuntu 的 libopencolorio-dev 只安装 pkg-config（OpenColorIO.pc），不提供 CMake
  # config 包，因此纯 CONFIG 模式在 Linux 上必然失败（CI 与本地发行版构建都会静默退回内置后端）。
  # 此处补 pkg-config 兜底并构造同名导入目标，保持后续逻辑（含 MSVC ABI 校验）完全不变。
  if(NOT TARGET OpenColorIO::OpenColorIO)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(_yacut_ocio_pc QUIET IMPORTED_TARGET OpenColorIO)
      if(TARGET PkgConfig::_yacut_ocio_pc)
        # 后端实现依赖 OCIO 2.2+ 的 BuiltinConfigRegistry / Config::CreateFromBuiltinConfig；
        # Debian/Ubuntu 24.04 官方包仍是 2.1.x，版本不足时回退内置后端而非编译失败。
        if(_yacut_ocio_pc_VERSION VERSION_GREATER_EQUAL 2.2)
          add_library(OpenColorIO::OpenColorIO ALIAS PkgConfig::_yacut_ocio_pc)
          set(OpenColorIO_VERSION "${_yacut_ocio_pc_VERSION}")
        else()
          message(STATUS "YACut: 忽略 OpenColorIO ${_yacut_ocio_pc_VERSION}"
                         "（需要 >= 2.2 的 BuiltinConfig API），回退内置色彩管理后端")
        endif()
      endif()
    endif()
  endif()
  # 拒绝 ABI 不兼容的包：MSVC 不能链接 MinGW/Unix 归档（.a / .dll.a），强行使用会把对方
  # 的 sysroot 与 libstdc++ 头带进 cl 的编译行（典型症状是 corecrt.h 与 cstddef 冲突）。
  set(_yacut_ocio_compatible TRUE)
  set(_ocio_implib "")
  if(MSVC AND TARGET OpenColorIO::OpenColorIO)
    foreach(_prop IN ITEMS
        IMPORTED_IMPLIB
        IMPORTED_IMPLIB_RELEASE
        IMPORTED_IMPLIB_RELWITHDEBINFO
        IMPORTED_IMPLIB_DEBUG
        IMPORTED_IMPLIB_NOCONFIG
        IMPORTED_LOCATION
        IMPORTED_LOCATION_RELEASE
        IMPORTED_LOCATION_RELWITHDEBINFO
        IMPORTED_LOCATION_DEBUG
        IMPORTED_LOCATION_NOCONFIG)
      get_target_property(_prop_val OpenColorIO::OpenColorIO ${_prop})
      if(_prop_val AND _prop_val MATCHES "\\.(dll\\.a|a)$")
        set(_yacut_ocio_compatible FALSE)
        if(NOT _ocio_implib)
          set(_ocio_implib "${_prop_val}")
        endif()
      endif()
    endforeach()
    get_target_property(_ocio_incs OpenColorIO::OpenColorIO INTERFACE_INCLUDE_DIRECTORIES)
    foreach(_inc IN LISTS _ocio_incs)
      if(_inc MATCHES "[Mm][Ii][Nn][Gg][Ww]|msys")
        set(_yacut_ocio_compatible FALSE)
        if(NOT _ocio_implib)
          set(_ocio_implib "${_inc}")
        endif()
      endif()
    endforeach()
  endif()
  if(TARGET OpenColorIO::OpenColorIO AND _yacut_ocio_compatible
     AND NOT OpenColorIO_VERSION VERSION_LESS 2.2)
    set(YACUT_OCIO_ENABLED ON CACHE INTERNAL "OpenColorIO v2 是否可用")
    target_sources(yacut_core PRIVATE ocio_color_backend.cpp)
    target_link_libraries(yacut_core PRIVATE OpenColorIO::OpenColorIO)
    message(STATUS "YACut: 启用桌面端 OpenColorIO v2 色彩管理后端 (${OpenColorIO_VERSION})")
  elseif(TARGET OpenColorIO::OpenColorIO)
    message(STATUS "YACut: 忽略与 MSVC 不兼容的 OpenColorIO (${_ocio_implib})，回退内置色彩管理后端；"
                   "如需启用请用 vcpkg 安装 opencolorio:x64-windows，或指定 MSVC 构建的 OpenColorIO_DIR")
  else()
    message(STATUS "YACut: 未找到可用的 OpenColorIO（要求 >= 2.2），回退轻量内置色彩管理后端")
  endif()
endif()

yacut_set_project_options(yacut_core)
