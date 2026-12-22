if(NOT IOS)
  return()
endif()

enable_language(Swift)
enable_language(OBJCXX)

set(YACUT_IOS_BUNDLE_ID "com.yacut.preview.ios" CACHE STRING "Bundle identifier for YACut iOS Preview app")
set(YACUT_IOS_DEVELOPMENT_TEAM "" CACHE STRING "Optional Apple Development Team ID for device signing")

set(YACUT_IOS_PREVIEW_SOURCES
  Bridge/YACutPreviewEngine.h
  Bridge/YACutPreviewEngine.mm
  Sources/YACutPreviewApp.swift
  Sources/PreviewViewModel.swift
  Sources/MetalCanvasView.swift
  Sources/ContentView.swift
  Sources/DraftPickerSheet.swift
  Sources/ExportSheet.swift
  Sources/MetricsOverlayView.swift
)

add_executable(yacut_ios_preview MACOSX_BUNDLE ${YACUT_IOS_PREVIEW_SOURCES})

set_source_files_properties(Bridge/YACutPreviewEngine.mm PROPERTIES
  COMPILE_OPTIONS "-fobjc-arc"
)

target_include_directories(yacut_ios_preview PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/Bridge"
  "${PROJECT_SOURCE_DIR}/apps"
)

target_link_libraries(yacut_ios_preview PRIVATE
  YACut::yacut
  "-framework UIKit"
  "-framework SwiftUI"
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
  XCODE_ATTRIBUTE_SWIFT_OBJC_BRIDGING_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/Bridge/YACutPreviewEngine.h"
  XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC "YES"
  XCODE_ATTRIBUTE_ENABLE_BITCODE "NO"
  XCODE_ATTRIBUTE_GENERATE_INFOPLIST_FILE "NO"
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

# 将 720p 示例草稿、素材、字体与特效包打包进 .app/SampleData，保持与 tests/data 相同的相对路径层级。
add_custom_command(TARGET yacut_ios_preview POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E remove_directory "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData"
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData/drafts"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/tests/data/media-720p" "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData/media-720p"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/tests/data/fonts" "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData/fonts"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/tests/data/packages" "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData/packages"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/tests/data/subtitles" "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData/subtitles"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/09-preview-reverse-edit-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/10-preview-video-embedded-audio-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/12-preview-image-overlay-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/13-preview-renderplan-overlap-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/14-preview-phase-b-transform-rotation-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/15-preview-phase-b-crop-opacity-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/16-preview-phase-b-audio-ducking-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/17-preview-yafx-burn-wipe-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/18-preview-yafx-lua-burn-wipe-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/19-preview-yafx-multipass-glow-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/20-preview-yafx-clip-effect-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/21-preview-blend-stretch-loudness-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/23-preview-text-rich-spans-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/24-preview-text-layered-pip-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/25-preview-subtitle-burnin-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/27-preview-rtl-arabic-bidi-720p.json"
    "${PROJECT_SOURCE_DIR}/tests/data/drafts/28-preview-subtitle-spans-720p.json"
    "$<TARGET_BUNDLE_DIR:yacut_ios_preview>/SampleData/drafts"
  COMMENT "Bundling YACut 720p sample drafts and media assets into iOS app"
)
