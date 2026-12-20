# 统一的编译选项：C++20 + 协程、严格告警。
# 协程配置说明：本工程所有协程代码由 C++20 标准协程提供，不引入第三方协程库。
# 约束：异常不得跨越 co_await 边界（Android 侧可能以 -fno-exceptions 编译），
#      协程与平台回调边界统一用错误码/expected 传递失败。
function(yacut_set_project_options target)
  target_compile_features(${target} PUBLIC cxx_std_20)

  set(yacut_warnings "")
  if(MSVC)
    list(APPEND yacut_warnings /W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
    if(YACUT_WARNINGS_AS_ERRORS)
      list(APPEND yacut_warnings /WX)
    endif()
  else()
    list(APPEND yacut_warnings -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor)
    if(YACUT_WARNINGS_AS_ERRORS)
      list(APPEND yacut_warnings -Werror)
    endif()
  endif()

  target_compile_options(${target} PRIVATE ${yacut_warnings})
  if(COMMAND yacut_apply_sanitizers)
    yacut_apply_sanitizers(${target})
  endif()
endfunction()
