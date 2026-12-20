# Vendored MIT static build of ThorVG v1.0.0 (SW rasterizer + SVG + Lottie + embedded PNG/JPG/Raw loaders).

add_library(yacut_thorvg STATIC
  src/common/tvgColor.cpp
  src/common/tvgCompressor.cpp
  src/common/tvgMath.cpp
  src/common/tvgStr.cpp

  src/renderer/tvgAccessor.cpp
  src/renderer/tvgAnimation.cpp
  src/renderer/tvgCanvas.cpp
  src/renderer/tvgFill.cpp
  src/renderer/tvgInitializer.cpp
  src/renderer/tvgLoader.cpp
  src/renderer/tvgPaint.cpp
  src/renderer/tvgPicture.cpp
  src/renderer/tvgRender.cpp
  src/renderer/tvgSaver.cpp
  src/renderer/tvgScene.cpp
  src/renderer/tvgShape.cpp
  src/renderer/tvgTaskScheduler.cpp
  src/renderer/tvgText.cpp

  src/renderer/sw_engine/tvgSwFill.cpp
  src/renderer/sw_engine/tvgSwImage.cpp
  src/renderer/sw_engine/tvgSwMath.cpp
  src/renderer/sw_engine/tvgSwMemPool.cpp
  src/renderer/sw_engine/tvgSwPostEffect.cpp
  src/renderer/sw_engine/tvgSwRaster.cpp
  src/renderer/sw_engine/tvgSwRenderer.cpp
  src/renderer/sw_engine/tvgSwRle.cpp
  src/renderer/sw_engine/tvgSwShape.cpp
  src/renderer/sw_engine/tvgSwStroke.cpp

  src/loaders/svg/tvgSvgCssStyle.cpp
  src/loaders/svg/tvgSvgLoader.cpp
  src/loaders/svg/tvgSvgPath.cpp
  src/loaders/svg/tvgSvgSceneBuilder.cpp
  src/loaders/svg/tvgSvgUtil.cpp
  src/loaders/svg/tvgXmlParser.cpp

  src/loaders/lottie/tvgLottieAnimation.cpp
  src/loaders/lottie/tvgLottieBuilder.cpp
  src/loaders/lottie/tvgLottieExpressions.cpp
  src/loaders/lottie/tvgLottieInterpolator.cpp
  src/loaders/lottie/tvgLottieLoader.cpp
  src/loaders/lottie/tvgLottieModel.cpp
  src/loaders/lottie/tvgLottieModifier.cpp
  src/loaders/lottie/tvgLottieParser.cpp
  src/loaders/lottie/tvgLottieParserHandler.cpp

  src/loaders/png/tvgLodePng.cpp
  src/loaders/png/tvgPngLoader.cpp
  src/loaders/jpg/tvgJpgd.cpp
  src/loaders/jpg/tvgJpgLoader.cpp
  src/loaders/raw/tvgRawLoader.cpp
)

target_include_directories(yacut_thorvg
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/inc>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/loaders/lottie>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer/sw_engine"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/loaders"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/loaders/svg"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/loaders/png"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/loaders/jpg"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/loaders/raw"
)

target_compile_definitions(yacut_thorvg
  PUBLIC TVG_STATIC
)

# tvgCommon.h 在 _WIN32 下直接包含 <windows.h>，其 min/max 宏会把 tvgRender.h 里的
# std::min/std::max 展开成语法错误（MSVC 报 C2589/C2059）。ThorVG 自身不做 NOMINMAX，
# 因此由构建侧定义，避免改动 vendored 源码。
if(WIN32)
  target_compile_definitions(yacut_thorvg PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

set_target_properties(yacut_thorvg PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  POSITION_INDEPENDENT_CODE ON
)

if(UNIX AND NOT APPLE AND NOT ANDROID)
  target_link_libraries(yacut_thorvg PRIVATE pthread m)
endif()

if(MSVC)
  target_compile_options(yacut_thorvg PRIVATE /W0)
else()
  target_compile_options(yacut_thorvg PRIVATE -w)
endif()

# MSVC ASan 要求同一二进制内的所有 C++ 目标使用一致的 STL 容器注解标志（annotate_vector/annotate_string），
# 否则链接期会报 LNK2038。
if(COMMAND yacut_apply_sanitizers)
  yacut_apply_sanitizers(yacut_thorvg)
endif()
