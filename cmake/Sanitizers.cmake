# Sanitizer & Fuzzing instrumentation support (ASan / UBSan / TSan / libFuzzer).
#
# Options (defined in root CMakeLists.txt):
#   YACUT_ENABLE_ASAN   - AddressSanitizer (+ LeakSanitizer on Linux)
#   YACUT_ENABLE_UBSAN  - UndefinedBehaviorSanitizer (-fno-sanitize-recover=all)
#   YACUT_ENABLE_TSAN   - ThreadSanitizer (mutually exclusive with ASan)
#   YACUT_BUILD_FUZZERS - Build fuzz harnesses under tests/fuzz/
#   YACUT_FUZZER_ENGINE - "standalone" (deterministic corpus+mutation runner for
#                         CTest on any compiler/OS) or "libfuzzer" (Clang
#                         -fsanitize=fuzzer continuous fuzzing)

if(YACUT_ENABLE_ASAN AND YACUT_ENABLE_TSAN)
  message(FATAL_ERROR "YACUT_ENABLE_ASAN and YACUT_ENABLE_TSAN are mutually exclusive.")
endif()

set(_yacut_san_list "")
if(YACUT_ENABLE_ASAN)
  list(APPEND _yacut_san_list "address")
endif()
if(YACUT_ENABLE_UBSAN)
  list(APPEND _yacut_san_list "undefined")
endif()
if(YACUT_ENABLE_TSAN)
  list(APPEND _yacut_san_list "thread")
endif()

set(YACUT_SANITIZER_COMPILE_FLAGS "")
set(YACUT_SANITIZER_LINK_FLAGS "")

if(_yacut_san_list)
  string(JOIN "," _yacut_san_csv ${_yacut_san_list})
  if(MSVC)
    if(YACUT_ENABLE_ASAN)
      list(APPEND YACUT_SANITIZER_COMPILE_FLAGS /fsanitize=address)
    else()
      message(WARNING "MSVC only supports AddressSanitizer; ignoring UBSan/TSan flags.")
    endif()
  elseif(MINGW)
    if(YACUT_ENABLE_ASAN OR YACUT_ENABLE_TSAN)
      message(FATAL_ERROR "MinGW GCC does not ship libasan/libtsan; use MSVC (ASan) or Linux/macOS (ASan/TSan).")
    endif()
    if(YACUT_ENABLE_UBSAN)
      # MinGW GCC does not ship libubsan; trap-on-error mode requires zero runtime library
      # and aborts immediately on any undefined behavior.
      list(APPEND YACUT_SANITIZER_COMPILE_FLAGS
        "-fsanitize=undefined"
        "-fsanitize-undefined-trap-on-error"
        "-fno-omit-frame-pointer"
      )
    endif()
  else()
    list(APPEND YACUT_SANITIZER_COMPILE_FLAGS
      "-fsanitize=${_yacut_san_csv}"
      "-fno-omit-frame-pointer"
      "-fno-optimize-sibling-calls"
    )
    if(YACUT_ENABLE_UBSAN)
      list(APPEND YACUT_SANITIZER_COMPILE_FLAGS "-fno-sanitize-recover=all")
    endif()
    list(APPEND YACUT_SANITIZER_LINK_FLAGS "-fsanitize=${_yacut_san_csv}")
  endif()
  message(STATUS "YACut sanitizers enabled: ${_yacut_san_csv}")
endif()

# When libFuzzer engine is selected, instrument project targets with fuzzer-no-link
# so coverage feedback covers core/draft/effect code without conflicting with main().
if(YACUT_BUILD_FUZZERS AND YACUT_FUZZER_ENGINE STREQUAL "libfuzzer")
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "YACUT_FUZZER_ENGINE=libfuzzer requires Clang (got ${CMAKE_CXX_COMPILER_ID}).")
  endif()
  list(APPEND YACUT_SANITIZER_COMPILE_FLAGS "-fsanitize=fuzzer-no-link")
  list(APPEND YACUT_SANITIZER_LINK_FLAGS "-fsanitize=fuzzer-no-link")
  message(STATUS "YACut libFuzzer coverage instrumentation enabled")
endif()

function(yacut_apply_sanitizers target)
  if(YACUT_SANITIZER_COMPILE_FLAGS)
    target_compile_options(${target} PRIVATE ${YACUT_SANITIZER_COMPILE_FLAGS})
  endif()
  if(YACUT_SANITIZER_LINK_FLAGS)
    target_link_options(${target} PRIVATE ${YACUT_SANITIZER_LINK_FLAGS})
  endif()
endfunction()
