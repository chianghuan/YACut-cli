# Install rules, RPATH setup, and CPack archive configuration for YACut CLI.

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

if(EXISTS "${PROJECT_SOURCE_DIR}/docs/schema")
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/docs/schema"
    DESTINATION share/yacut
  )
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
