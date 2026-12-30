add_library(yacut_effect STATIC
  sha256.cpp
  spirv_validator.cpp
  shader_compiler.cpp
  effect_manifest.cpp
  effect_package.cpp
  effect_evaluator.cpp
  lua_dsl_anim.cpp
  lua_dsl_svg.cpp
  lua_dsl_text.cpp
  lua_dsl_canvas.cpp
  lua_effect_evaluator.cpp
)

add_library(yacut::effect ALIAS yacut_effect)

target_include_directories(yacut_effect PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_include_directories(yacut_effect SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)

target_link_libraries(yacut_effect
  PUBLIC
    yacut::core
  PRIVATE
    yacut_vector
    yacut_text
    yacut_miniz
    yacut_lua54
    yacut_glslang
    yacut_spirv_cross
)

yacut_set_project_options(yacut_effect)

# shader_compiler.cpp catches spirv_cross::CompilerError internally when MSL transpilation is active.
if(YACUT_ENABLE_MSL_TRANSPILER AND NOT MSVC)
  set_source_files_properties(shader_compiler.cpp PROPERTIES COMPILE_FLAGS "-fexceptions")
endif()
