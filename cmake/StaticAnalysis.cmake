# 静态检查入口：cmake --build <build-dir> --target static-check
# 依赖 compile_commands.json，因此顶层已开启 CMAKE_EXPORT_COMPILE_COMMANDS。
find_program(YACUT_CLANG_TIDY NAMES clang-tidy)

if(YACUT_CLANG_TIDY)
  file(GLOB_RECURSE YACUT_STATIC_CHECK_SOURCES CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/src/yacut/*.cpp"
  )
  # 鸿蒙平台独立后端不纳入主机端全量 clang-tidy 扫描。
  list(FILTER YACUT_STATIC_CHECK_SOURCES EXCLUDE REGEX "[\\\\/]platform[\\\\/]ohos[\\\\/]")
  add_custom_target(static-check
    COMMAND ${YACUT_CLANG_TIDY} -p "${PROJECT_BINARY_DIR}" --quiet ${YACUT_STATIC_CHECK_SOURCES}
    COMMENT "运行 clang-tidy 静态检查"
    VERBATIM
  )
else()
  add_custom_target(static-check
    COMMAND ${CMAKE_COMMAND} -E echo "未找到 clang-tidy，跳过静态检查"
  )
endif()
