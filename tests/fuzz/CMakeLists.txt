# Fuzz test targets for untrusted input parsers & sandboxes.
#
# Dual-mode engine:
#   - YACUT_FUZZER_ENGINE=standalone (default): links fuzz_standalone_main.cpp and
#     registers CTest regression tests running seed corpus + deterministic mutations
#     on all compilers/platforms (GCC / MinGW / MSVC / Clang).
#   - YACUT_FUZZER_ENGINE=libfuzzer: links Clang -fsanitize=fuzzer for continuous
#     coverage-guided fuzzing (`./fuzz_draft_parser corpus/draft -max_total_time=60`).

function(yacut_add_fuzz_target name source corpus_dir)
  set(_extra_libs ${ARGN})
  if(YACUT_FUZZER_ENGINE STREQUAL "libfuzzer")
    add_executable(${name} ${source})
    target_link_options(${name} PRIVATE "-fsanitize=fuzzer")
  else()
    add_executable(${name} ${source} fuzz_standalone_main.cpp)
  endif()

  target_link_libraries(${name} PRIVATE yacut::core ${_extra_libs})
  yacut_set_project_options(${name})

  if(YACUT_FUZZER_ENGINE STREQUAL "standalone")
    add_test(NAME ${name}_corpus
      COMMAND ${name} --mutate 300 "${corpus_dir}"
    )
    set_tests_properties(${name}_corpus PROPERTIES LABELS "fuzz")
  endif()
endfunction()

yacut_add_fuzz_target(fuzz_draft_parser
  fuzz_draft_parser.cpp
  "${PROJECT_SOURCE_DIR}/tests/data/drafts"
)

yacut_add_fuzz_target(fuzz_cube_lut
  fuzz_cube_lut.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/corpus/cube_lut"
)

yacut_add_fuzz_target(fuzz_icc_profile
  fuzz_icc_profile.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/corpus/icc_profile"
)

yacut_add_fuzz_target(fuzz_spirv_validator
  fuzz_spirv_validator.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/corpus/spirv"
  yacut::effect
)

yacut_add_fuzz_target(fuzz_effect_manifest
  fuzz_effect_manifest.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/corpus/effect_manifest"
  yacut::effect
)

yacut_add_fuzz_target(fuzz_lua_effect
  fuzz_lua_effect.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/corpus/lua_effect"
  yacut::effect
)
