add_library(yacut_text STATIC
  subtitle_codec.cpp
  subtitle_srt.cpp
  subtitle_vtt.cpp
  subtitle_ass.cpp
  subtitle_asr_json.cpp
  utf_utils.cpp
  font_face_loader.cpp
  system_font_locator.cpp
  font_registry.cpp
  text_shaper.cpp
  text_layout.cpp
  text_animator_padding.cpp
  text_animator.cpp
  glyph_raster_cache.cpp
  text_rasterizer.cpp
)

add_library(yacut::text ALIAS yacut_text)

target_include_directories(yacut_text PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
# vendored nlohmann/json 按 SYSTEM PRIVATE 引入，零第三方头泄漏。
target_include_directories(yacut_text SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)

target_link_libraries(yacut_text
  PUBLIC
    yacut::core
  PRIVATE
    yacut_freetype
    yacut_harfbuzz
    yacut_sheenbidi
    yacut_libunibreak
    yacut_thorvg
)

if(WIN32)
  target_sources(yacut_text PRIVATE platform/system_font_windows.cpp)
  target_link_libraries(yacut_text PRIVATE dwrite)
elseif(APPLE)
  target_sources(yacut_text PRIVATE platform/system_font_apple.cpp)
  target_link_libraries(yacut_text PRIVATE
    "-framework CoreText"
    "-framework CoreFoundation"
  )
elseif(ANDROID OR OHOS OR CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  target_sources(yacut_text PRIVATE platform/system_font_mobile.cpp)
  target_link_libraries(yacut_text PRIVATE ${CMAKE_DL_LIBS})
elseif(UNIX)
  target_sources(yacut_text PRIVATE platform/system_font_linux.cpp)
  target_link_libraries(yacut_text PRIVATE ${CMAKE_DL_LIBS})
endif()

yacut_set_project_options(yacut_text)
