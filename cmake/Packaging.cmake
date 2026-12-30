# Install rules, SDK CMake package export, RPATH setup, and CPack configuration.

include(CMakePackageConfigHelpers)

if(TARGET yacut)
  if(APPLE)
    set_target_properties(yacut PROPERTIES
      INSTALL_RPATH "@loader_path"
      BUILD_WITH_INSTALL_RPATH FALSE
    )
  elseif(UNIX)
    set_target_properties(yacut PROPERTIES
      INSTALL_RPATH "$ORIGIN"
      BUILD_WITH_INSTALL_RPATH FALSE
    )
  endif()

  install(TARGETS yacut
    EXPORT YACutTargets
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    FILE_SET HEADERS DESTINATION include
  )

  if(NOT YACUT_BUILD_SHARED AND YACUT_STATIC_EXPORT_TARGETS)
    install(TARGETS ${YACUT_STATIC_EXPORT_TARGETS}
      EXPORT YACutTargets
      ARCHIVE DESTINATION lib/yacut_internal
    )
    install(FILES "${PROJECT_SOURCE_DIR}/cmake/FindFFMPEG.cmake"
      DESTINATION lib/cmake/YACut
    )
  endif()

  install(EXPORT YACutTargets
    FILE YACutTargets.cmake
    NAMESPACE YACut::
    DESTINATION lib/cmake/YACut
  )

  if(YACUT_BUILD_SHARED)
    set(YACUT_CONFIG_IS_SHARED ON)
  else()
    set(YACUT_CONFIG_IS_SHARED OFF)
  endif()
  if(YACUT_OCIO_ENABLED)
    set(YACUT_CONFIG_HAS_OCIO ON)
  else()
    set(YACUT_CONFIG_HAS_OCIO OFF)
  endif()

  configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/YACutConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/YACutConfig.cmake"
    INSTALL_DESTINATION lib/cmake/YACut
  )

  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/generated/YACutConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
  )

  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/generated/YACutConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/YACutConfigVersion.cmake"
    DESTINATION lib/cmake/YACut
  )
endif()

if(TARGET yacut_cli)
  if(APPLE)
    set_target_properties(yacut_cli PROPERTIES
      INSTALL_RPATH "@executable_path/../lib"
      BUILD_WITH_INSTALL_RPATH FALSE
    )
  elseif(UNIX)
    set_target_properties(yacut_cli PROPERTIES
      INSTALL_RPATH "$ORIGIN/../lib"
      BUILD_WITH_INSTALL_RPATH FALSE
    )
  endif()

  install(TARGETS yacut_cli
    RUNTIME DESTINATION bin
  )
endif()

set(_yacut_license_files "")
foreach(_yacut_lic IN ITEMS "LICENSE" "LICENSE-COMMERCIAL.md")
  if(EXISTS "${PROJECT_SOURCE_DIR}/${_yacut_lic}")
    list(APPEND _yacut_license_files "${PROJECT_SOURCE_DIR}/${_yacut_lic}")
  endif()
endforeach()
if(_yacut_license_files)
  install(FILES ${_yacut_license_files}
    DESTINATION share/yacut/licenses
  )
endif()

set(_yacut_third_party_license_components
  thorvg
  miniz
  lua54
  nlohmann
  freetype
  harfbuzz
  sheenbidi
  libunibreak
  spirv_cross
  glslang
)
foreach(_yacut_tp_comp IN LISTS _yacut_third_party_license_components)
  set(_yacut_tp_dir "${PROJECT_SOURCE_DIR}/third_party/${_yacut_tp_comp}")
  if(IS_DIRECTORY "${_yacut_tp_dir}")
    file(GLOB _yacut_tp_lics
      "${_yacut_tp_dir}/LICENSE*"
      "${_yacut_tp_dir}/LICENCE*"
      "${_yacut_tp_dir}/COPYING*"
      "${_yacut_tp_dir}/NOTICE*"
      "${_yacut_tp_dir}/FTL*"
      "${_yacut_tp_dir}/docs/FTL*"
    )
    list(FILTER _yacut_tp_lics EXCLUDE REGEX "(^|/)[Gg][Pp][Ll][^/]*$")
    list(REMOVE_DUPLICATES _yacut_tp_lics)
    if(_yacut_tp_lics)
      install(FILES ${_yacut_tp_lics}
        DESTINATION "share/yacut/licenses/third_party/${_yacut_tp_comp}"
      )
    endif()
  endif()
endforeach()

if(EXISTS "${PROJECT_SOURCE_DIR}/scripts/package/generate-notices.py")
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    set(_yacut_notices_flavor "agpl")
    if(DEFINED YACUT_ALLOW_GPL_CODECS AND NOT YACUT_ALLOW_GPL_CODECS)
      set(_yacut_notices_flavor "commercial")
    endif()
    set(_yacut_generated_notices "${CMAKE_CURRENT_BINARY_DIR}/generated/THIRD_PARTY_NOTICES.txt")
    execute_process(
      COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/package/generate-notices.py"
        --repo-root "${PROJECT_SOURCE_DIR}"
        --output "${_yacut_generated_notices}"
        --flavor "${_yacut_notices_flavor}"
      RESULT_VARIABLE _yacut_notices_rc
      OUTPUT_QUIET
      ERROR_QUIET
    )
    if(_yacut_notices_rc EQUAL 0 AND EXISTS "${_yacut_generated_notices}")
      install(FILES "${_yacut_generated_notices}"
        DESTINATION share/yacut/licenses
      )
    endif()
  endif()
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/docs/schema")
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/docs/schema"
    DESTINATION share/yacut
  )
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/assets/fonts")
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/assets/fonts"
    DESTINATION share/yacut
  )
  file(GLOB _yacut_font_lics "${PROJECT_SOURCE_DIR}/assets/fonts/LICENSE*")
  if(_yacut_font_lics)
    install(FILES ${_yacut_font_lics}
      DESTINATION share/yacut/licenses/third_party/fonts
    )
  endif()
endif()

# Normalize OS and ARCH labels for CPack package file naming.
if(WIN32)
  set(_yacut_pkg_os "windows")
elseif(APPLE)
  set(_yacut_pkg_os "macos")
elseif(UNIX)
  set(_yacut_pkg_os "linux")
else()
  string(TOLOWER "${CMAKE_SYSTEM_NAME}" _yacut_pkg_os)
endif()

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _yacut_proc_lower)
if(_yacut_proc_lower MATCHES "^(x86_64|amd64)$")
  set(_yacut_pkg_arch "x86_64")
elseif(_yacut_proc_lower MATCHES "^(arm64|aarch64)$")
  set(_yacut_pkg_arch "arm64")
elseif("${_yacut_proc_lower}" STREQUAL "")
  set(_yacut_pkg_arch "unknown")
else()
  set(_yacut_pkg_arch "${_yacut_proc_lower}")
endif()

set(CPACK_PACKAGE_NAME "yacut")
set(CPACK_PACKAGE_VENDOR "YACut")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "YACut headless video editing CLI")
if(EXISTS "${PROJECT_SOURCE_DIR}/LICENSE")
  set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE")
endif()

if(WIN32)
  set(CPACK_GENERATOR "ZIP")
else()
  set(CPACK_GENERATOR "TGZ")
endif()

set(CPACK_PACKAGE_FILE_NAME "yacut-${PROJECT_VERSION}-${_yacut_pkg_os}-${_yacut_pkg_arch}")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)

include(CPack)
