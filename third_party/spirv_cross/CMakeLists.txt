# Vendored Apache-2.0 minimal static build of Khronos SPIRV-Cross (MSL 2.3 transpiler).
# Only compiled and linked on Apple platforms (macOS / iOS) or when explicitly enabled via
# -DYACUT_ENABLE_MSL_TRANSPILER=ON for cross-platform .metal pre-packing; on non-Metal platforms
# (Windows / Linux / Android / OHOS) this becomes a 0-byte INTERFACE target so SPIRV-Cross is
# completely absent from the compiled binary.

if(APPLE)
  set(_yacut_default_msl_transpiler ON)
else()
  set(_yacut_default_msl_transpiler OFF)
endif()
option(YACUT_ENABLE_MSL_TRANSPILER
  "编译并链接 SPIRV-Cross MSL 转译器（Apple Metal 平台默认开启；非 Metal 平台默认关闭以避免打入二进制）"
  ${_yacut_default_msl_transpiler})

if(YACUT_ENABLE_MSL_TRANSPILER)
  add_library(yacut_spirv_cross STATIC
    spirv_cfg.cpp
    spirv_cross.cpp
    spirv_cross_parsed_ir.cpp
    spirv_cross_util.cpp
    spirv_glsl.cpp
    spirv_msl.cpp
    spirv_parser.cpp
  )

  target_include_directories(yacut_spirv_cross SYSTEM PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
  )

  target_compile_definitions(yacut_spirv_cross INTERFACE YACUT_HAS_SPIRV_CROSS_MSL=1)

  if(WIN32)
    target_compile_definitions(yacut_spirv_cross PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()

  set_target_properties(yacut_spirv_cross PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
  )

  # Keep SPIRV-Cross exception mode active (never SPIRV_CROSS_EXCEPTIONS_TO_ASSERTIONS);
  # shader_compiler.cpp catches spirv_cross::CompilerError internally and converts to core::Expected.
  if(MSVC)
    target_compile_options(yacut_spirv_cross PRIVATE /W0 /EHsc $<$<CONFIG:DEBUG>:/bigobj>)
  else()
    target_compile_options(yacut_spirv_cross PRIVATE -w -fexceptions)
  endif()

  if(COMMAND yacut_apply_sanitizers)
    yacut_apply_sanitizers(yacut_spirv_cross)
  endif()
else()
  add_library(yacut_spirv_cross INTERFACE)
  target_compile_definitions(yacut_spirv_cross INTERFACE YACUT_HAS_SPIRV_CROSS_MSL=0)
endif()
