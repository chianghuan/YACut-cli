# Vendored MIT single-file miniz v3.0.2 for cross-platform .yafx ZIP archive reading.

add_library(yacut_miniz STATIC
  miniz.c
)

target_include_directories(yacut_miniz SYSTEM PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
)

# 禁用 DOS->time_t 转换中的 mktime()/tzset() 调用：.yafx 仅需文件名与内容，
# 避免多线程并发解包（EffectPackageRegistry::load_from_zip_bytes）时触发 libc 全局时区缓存竞态。
target_compile_definitions(yacut_miniz PUBLIC MINIZ_NO_TIME)

set_target_properties(yacut_miniz PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(MSVC)
  target_compile_options(yacut_miniz PRIVATE /W0)
else()
  target_compile_options(yacut_miniz PRIVATE -w)
endif()
