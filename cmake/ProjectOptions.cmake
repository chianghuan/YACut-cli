# 统一的编译选项：C++20 + 协程、严格告警。
# 协程配置说明：本工程所有协程代码由 C++20 标准协程提供，不引入第三方协程库。
# 约束：异常不得跨越 co_await 边界（Android 侧可能以 -fno-exceptions 编译），
#      协程与平台回调边界统一用错误码/expected 传递失败。
function(yacut_set_project_options target)
  target_compile_features(${target} PUBLIC cxx_std_20)

  set(yacut_warnings "")
  if(MSVC)
    list(APPEND yacut_warnings /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
    # C4251/C4275：dllexport 类含 STL 成员（std::vector / std::function / std::string）时的经典告警。
    # 本 SDK 的 ABI 契约是「同一工具链 + 同一 STL 版本」，与 Boost / Qt 等 C++ 库一致；
    # 真正做到隔离需要把公开面全部 PIMPL 化，成本远高于收益，故在此显式关闭。
    list(APPEND yacut_warnings /wd4251 /wd4275)
    # C4324：alignas(128) 的缓存行隔离必然触发「结构被填充」，属预期行为而非缺陷。
    list(APPEND yacut_warnings /wd4324)
    # C4996：getenv 等 CRT 函数在 MSVC 下被标记为不安全；本项目仅用于读取调试用环境变量。
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(YACUT_WARNINGS_AS_ERRORS)
      list(APPEND yacut_warnings /WX)
    endif()
  else()
    list(APPEND yacut_warnings -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor)
    # GCC < 14 对 C++20 带基类聚合体（如 AnimKeyframe<T>）使用 designated initializer 会误报
    # -Wmissing-field-initializers，仅在对应 GCC 版本关闭该单项告警。
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS "14.0")
      list(APPEND yacut_warnings -Wno-missing-field-initializers)
    endif()
    if(YACUT_WARNINGS_AS_ERRORS)
      list(APPEND yacut_warnings -Werror)
    endif()
  endif()

  target_compile_options(${target} PRIVATE ${yacut_warnings})

  # <windows.h> 会定义 min/max 宏，把 std::min/std::max 展开成语法错误（MSVC: C2589/C2059）。
  # 全仓统一关闭这两个宏，避免依赖包含顺序；WIN32_LEAN_AND_MEAN 同时裁掉 winsock 等重头文件。
  if(WIN32)
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()

  if(COMMAND yacut_apply_sanitizers)
    yacut_apply_sanitizers(${target})
  endif()
endfunction()
