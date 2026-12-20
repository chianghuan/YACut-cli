add_library(yacut_effect STATIC
  sha256.cpp
  spirv_validator.cpp
  effect_manifest.cpp
  effect_package.cpp
  effect_evaluator.cpp
  lua_effect_evaluator.cpp
)

add_library(yacut::effect ALIAS yacut_effect)

target_include_directories(yacut_effect PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_include_directories(yacut_effect SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)

target_link_libraries(yacut_effect
  PUBLIC
    yacut::core
  PRIVATE
    yacut_miniz
    yacut_lua54
)

yacut_set_project_options(yacut_effect)
