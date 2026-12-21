# 平台抽象层（HAL）：只允许出现纯虚接口、描述结构与错误码声明。
# 该层不得包含任何平台 SDK 头文件；平台差异通过后端实现 + 能力查询暴露。
#
# 库拆分：
#   yacut_hal        INTERFACE  —— 纯接口头文件（IVideoDecoder、IRenderer 等）
#   yacut_hal_mock   STATIC    —— null/mock 后端实现（供单元测试 & 缺省后端链接）

add_library(yacut_hal STATIC
  renderer.cpp
)
add_library(yacut::hal ALIAS yacut_hal)
target_include_directories(yacut_hal PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_compile_features(yacut_hal PUBLIC cxx_std_20)
target_link_libraries(yacut_hal PUBLIC yacut_core)
if(COMMAND yacut_apply_sanitizers)
  yacut_apply_sanitizers(yacut_hal)
endif()

# mock / null 后端实现。
add_library(yacut_hal_mock STATIC
  mock/mock_video_decoder.cpp
  mock/mock_renderer.cpp
  mock/mock_video_encoder.cpp
  mock/mock_audio_output.cpp
  mock/mock_audio_effect.cpp
  mock/mock_muxer.cpp
  mock/mock_backends.cpp
)

target_include_directories(yacut_hal_mock PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_features(yacut_hal_mock PUBLIC cxx_std_20)
target_link_libraries(yacut_hal_mock PUBLIC yacut::hal yacut_core)

add_library(yacut::hal::mock ALIAS yacut_hal_mock)
if(COMMAND yacut_apply_sanitizers)
  yacut_apply_sanitizers(yacut_hal_mock)
endif()
