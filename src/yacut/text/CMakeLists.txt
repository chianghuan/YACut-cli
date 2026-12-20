add_library(yacut_text STATIC
  subtitle_codec.cpp
  subtitle_srt.cpp
  subtitle_vtt.cpp
  subtitle_ass.cpp
  subtitle_asr_json.cpp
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
)

yacut_set_project_options(yacut_text)
