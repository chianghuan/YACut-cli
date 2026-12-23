if(NOT IOS)
  return()
endif()

enable_language(Swift)
enable_language(OBJCXX)

set(YACUT_IOS_BUNDLE_ID "com.yacut.preview.ios" CACHE STRING "Bundle identifier for YACut iOS Preview app")
set(YACUT_IOS_DEVELOPMENT_TEAM "" CACHE STRING "Optional Apple Development Team ID for device signing")

set(YACUT_IOS_SDK_DIR "${PROJECT_SOURCE_DIR}/proj/iOS/YACutSDK")

set(YACUT_IOS_PREVIEW_SOURCES
  "${YACUT_IOS_SDK_DIR}/YACut.h"
  "${YACUT_IOS_SDK_DIR}/Public/YACutTypes.h"
  "${YACUT_IOS_SDK_DIR}/Public/YACutMediaProbe.h"
  "${YACUT_IOS_SDK_DIR}/Public/YACutPlayer.h"
  "${YACUT_IOS_SDK_DIR}/Public/YACutExporter.h"
  "${YACUT_IOS_SDK_DIR}/Public/YACutGrabber.h"
  "${YACUT_IOS_SDK_DIR}/Public/YACutEditor.h"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutTypes.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutMediaProbe.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutPlayer.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutExporter.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutGrabber.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutEditor.mm"
  Sources/YACutPreviewApp.swift
  Sources/PreviewEngine.swift
  Sources/PreviewViewModel.swift
  Sources/MetalCanvasView.swift
  Sources/ContentView.swift
  Sources/DraftPickerSheet.swift
  Sources/DraftJsonSheet.swift
  Sources/ExportSheet.swift
  Sources/MetricsOverlayView.swift
  Assets.xcassets
)

set_source_files_properties(Assets.xcassets PROPERTIES
  MACOSX_PACKAGE_LOCATION Resources
)

add_executable(yacut_ios_preview MACOSX_BUNDLE ${YACUT_IOS_PREVIEW_SOURCES})

set_source_files_properties(
  "${YACUT_IOS_SDK_DIR}/Sources/YACutTypes.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutMediaProbe.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutPlayer.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutExporter.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutGrabber.mm"
  "${YACUT_IOS_SDK_DIR}/Sources/YACutEditor.mm"
  PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
)

target_include_directories(yacut_ios_preview PRIVATE
  "${YACUT_IOS_SDK_DIR}"
  "${YACUT_IOS_SDK_DIR}/Public"
  "${YACUT_IOS_SDK_DIR}/Sources"
)

target_link_libraries(yacut_ios_preview PRIVATE
  YACut::yacut
  "-framework UIKit"
  "-framework SwiftUI"
  "-framework Photos"
  "-framework PhotosUI"
  "-framework UniformTypeIdentifiers"
  "-framework QuartzCore"
  "-framework Metal"
  "-framework AVFoundation"
  "-framework AudioToolbox"
  "-framework VideoToolbox"
  "-framework CoreMedia"
  "-framework CoreVideo"
  "-framework ImageIO"
  "-framework CoreGraphics"
  "-framework Foundation"
)

set_target_properties(yacut_ios_preview PROPERTIES
  MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
  XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${YACUT_IOS_BUNDLE_ID}"
  XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET "15.0"
  XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
  XCODE_ATTRIBUTE_SWIFT_VERSION "5.0"
  XCODE_ATTRIBUTE_SWIFT_OBJC_BRIDGING_HEADER "${YACUT_IOS_SDK_DIR}/Public/YACutEditor.h"
  XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC "YES"
  XCODE_ATTRIBUTE_ENABLE_BITCODE "NO"
  XCODE_ATTRIBUTE_GENERATE_INFOPLIST_FILE "NO"
  XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME "AppIcon"
)

if(YACUT_IOS_DEVELOPMENT_TEAM)
  set_target_properties(yacut_ios_preview PROPERTIES
    XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${YACUT_IOS_DEVELOPMENT_TEAM}"
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Automatic"
  )
else()
  set_target_properties(yacut_ios_preview PROPERTIES
    XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
    XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO"
  )
endif()

add_custom_command(TARGET yacut_ios_preview POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E env
    TARGET_BUILD_DIR="$<TARGET_BUNDLE_DIR:yacut_ios_preview>/.."
    UNLOCALIZED_RESOURCES_FOLDER_PATH="$<TARGET_BUNDLE_DIR_NAME:yacut_ios_preview>"
    "${PROJECT_SOURCE_DIR}/proj/iOS/scripts/copy_sample_data.sh"
  COMMENT "Bundling YACut 720p sample drafts and media assets into iOS app"
)
