# Vendored BSD-3-Clause / Apache-2.0 minimal static build of Khronos glslang (GLSL -> SPIR-V 1.3 front-end only).
# Stripped of HLSL front-end, external SPIRV-Tools optimizer, CLI executables, and test suites.

set(_yacut_glslang_os_sources "")
if(WIN32)
  list(APPEND _yacut_glslang_os_sources glslang/OSDependent/Windows/ossource.cpp)
else()
  list(APPEND _yacut_glslang_os_sources glslang/OSDependent/Unix/ossource.cpp)
endif()

add_library(yacut_glslang STATIC
  glslang/GenericCodeGen/CodeGen.cpp
  glslang/GenericCodeGen/Link.cpp
  glslang/MachineIndependent/Constant.cpp
  glslang/MachineIndependent/InfoSink.cpp
  glslang/MachineIndependent/Initialize.cpp
  glslang/MachineIndependent/IntermTraverse.cpp
  glslang/MachineIndependent/Intermediate.cpp
  glslang/MachineIndependent/ParseContextBase.cpp
  glslang/MachineIndependent/ParseHelper.cpp
  glslang/MachineIndependent/PoolAlloc.cpp
  glslang/MachineIndependent/RemoveTree.cpp
  glslang/MachineIndependent/Scan.cpp
  glslang/MachineIndependent/ShaderLang.cpp
  glslang/MachineIndependent/SpirvIntrinsics.cpp
  glslang/MachineIndependent/SymbolTable.cpp
  glslang/MachineIndependent/Versions.cpp
  glslang/MachineIndependent/attribute.cpp
  glslang/MachineIndependent/glslang_tab.cpp
  glslang/MachineIndependent/intermOut.cpp
  glslang/MachineIndependent/iomapper.cpp
  glslang/MachineIndependent/limits.cpp
  glslang/MachineIndependent/linkValidate.cpp
  glslang/MachineIndependent/parseConst.cpp
  glslang/MachineIndependent/propagateNoContraction.cpp
  glslang/MachineIndependent/reflection.cpp
  glslang/MachineIndependent/preprocessor/Pp.cpp
  glslang/MachineIndependent/preprocessor/PpAtom.cpp
  glslang/MachineIndependent/preprocessor/PpContext.cpp
  glslang/MachineIndependent/preprocessor/PpScanner.cpp
  glslang/MachineIndependent/preprocessor/PpTokens.cpp
  glslang/ResourceLimits/ResourceLimits.cpp
  ${_yacut_glslang_os_sources}
  SPIRV/GlslangToSpv.cpp
  SPIRV/InReadableOrder.cpp
  SPIRV/Logger.cpp
  SPIRV/SpvBuilder.cpp
  SPIRV/SpvPostProcess.cpp
  SPIRV/SpvTools.cpp
  SPIRV/disassemble.cpp
  SPIRV/doc.cpp
)

target_include_directories(yacut_glslang SYSTEM PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
)

target_compile_definitions(yacut_glslang
  PUBLIC
    ENABLE_SPIRV
    ENABLE_OPT=0
)

if(WIN32)
  target_compile_definitions(yacut_glslang PRIVATE GLSLANG_OSINCLUDE_WIN32 NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MINGW AND CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    set_source_files_properties(glslang/OSDependent/Windows/ossource.cpp PROPERTIES COMPILE_FLAGS "-fpermissive")
  endif()
else()
  target_compile_definitions(yacut_glslang PRIVATE GLSLANG_OSINCLUDE_UNIX)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(yacut_glslang PRIVATE Threads::Threads)
endif()

set_target_properties(yacut_glslang PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(MSVC)
  target_compile_options(yacut_glslang PRIVATE /W0 $<$<CONFIG:DEBUG>:/bigobj>)
else()
  target_compile_options(yacut_glslang PRIVATE -w)
endif()

if(COMMAND yacut_apply_sanitizers)
  yacut_apply_sanitizers(yacut_glslang)
endif()
