# YACut Android NDK toolchain wrapper.
# Resolves the installed Android NDK automatically (preferring 28.2.13676358)
# and delegates to its official android.toolchain.cmake.

set(_yacut_ndk_root "")

foreach(_yacut_ndk_env IN ITEMS ANDROID_NDK_HOME ANDROID_NDK_ROOT ANDROID_NDK)
  if(NOT _yacut_ndk_root AND DEFINED ENV{${_yacut_ndk_env}} AND EXISTS "$ENV{${_yacut_ndk_env}}/build/cmake/android.toolchain.cmake")
    set(_yacut_ndk_root "$ENV{${_yacut_ndk_env}}")
  endif()
endforeach()

if(NOT _yacut_ndk_root)
  set(_yacut_sdk_candidates "")
  foreach(_yacut_sdk_env IN ITEMS ANDROID_HOME ANDROID_SDK_ROOT)
    if(DEFINED ENV{${_yacut_sdk_env}} AND IS_DIRECTORY "$ENV{${_yacut_sdk_env}}")
      list(APPEND _yacut_sdk_candidates "$ENV{${_yacut_sdk_env}}")
    endif()
  endforeach()
  if(DEFINED ENV{HOME})
    list(APPEND _yacut_sdk_candidates
      "$ENV{HOME}/Library/Android/sdk"
      "$ENV{HOME}/Android/Sdk"
    )
  endif()

  foreach(_yacut_sdk IN LISTS _yacut_sdk_candidates)
    if(EXISTS "${_yacut_sdk}/ndk/28.2.13676358/build/cmake/android.toolchain.cmake")
      set(_yacut_ndk_root "${_yacut_sdk}/ndk/28.2.13676358")
      break()
    endif()
    if(IS_DIRECTORY "${_yacut_sdk}/ndk")
      file(GLOB _yacut_ndk_versions RELATIVE "${_yacut_sdk}/ndk" "${_yacut_sdk}/ndk/*")
      list(SORT _yacut_ndk_versions COMPARE NATURAL ORDER DESCENDING)
      foreach(_yacut_ver IN LISTS _yacut_ndk_versions)
        if(EXISTS "${_yacut_sdk}/ndk/${_yacut_ver}/build/cmake/android.toolchain.cmake")
          set(_yacut_ndk_root "${_yacut_sdk}/ndk/${_yacut_ver}")
          break()
        endif()
      endforeach()
      if(_yacut_ndk_root)
        break()
      endif()
    endif()
  endforeach()
endif()

if(NOT _yacut_ndk_root)
  message(FATAL_ERROR
    "YACut Android toolchain: 未找到 Android NDK。\n"
    "请设置 ANDROID_NDK_HOME 或 ANDROID_HOME（推荐安装 NDK 28.2.13676358）。")
endif()

include("${_yacut_ndk_root}/build/cmake/android.toolchain.cmake")
