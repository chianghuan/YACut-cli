# Vendored Apache-2.0 minimal static build of Khronos SPIRV-Cross (reflection + MSL 2.3 transpiler).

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
