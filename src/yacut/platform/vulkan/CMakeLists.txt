# 跨平台 Vulkan GPU 渲染后端（Windows / Linux / Android / 鸿蒙共用；Apple 继续使用 Metal）。
# 约束：仅 vulkan_loader.cpp 按需动态加载 vulkan-1.dll / libvulkan.so.1，其余源码零 OS SDK 头文件依赖。

find_package(Vulkan QUIET)
find_program(YACUT_GLSLANG_VALIDATOR NAMES glslangValidator)
if(NOT YACUT_GLSLANG_VALIDATOR)
  find_program(YACUT_GLSLANG_VALIDATOR NAMES glslangValidator
    HINTS "$ENV{VULKAN_SDK}/bin" "/opt/homebrew/bin" "/usr/local/bin" "$ENV{HOME}/.homebrew/bin"
    NO_CMAKE_FIND_ROOT_PATH)
endif()

set(_YACUT_VULKAN_INC_DIRS "")
if(Vulkan_FOUND AND Vulkan_INCLUDE_DIRS)
  set(_YACUT_VULKAN_INC_DIRS "${Vulkan_INCLUDE_DIRS}")
elseif(TARGET Vulkan::Headers)
  get_target_property(_YACUT_VULKAN_INC_DIRS Vulkan::Headers INTERFACE_INCLUDE_DIRECTORIES)
else()
  find_path(_YACUT_VULKAN_HEADER_DIR NAMES vulkan/vulkan.h)
  if(_YACUT_VULKAN_HEADER_DIR)
    set(_YACUT_VULKAN_INC_DIRS "${_YACUT_VULKAN_HEADER_DIR}")
  endif()
endif()

if(NOT _YACUT_VULKAN_INC_DIRS)
  message(STATUS "Vulkan 头文件未找到，跳过 yacut_platform_vulkan 目标（回落 CPU 渲染）。")
  return()
endif()

if(NOT YACUT_GLSLANG_VALIDATOR)
  message(STATUS "glslangValidator 未找到，跳过 yacut_platform_vulkan 目标（回落 CPU 渲染）。")
  return()
endif()

set(YACUT_VULKAN_FOUND TRUE PARENT_SCOPE)
set(YACUT_VULKAN_INCLUDE_DIRS "${_YACUT_VULKAN_INC_DIRS}" CACHE INTERNAL "Vulkan 头文件目录")

set(VULKAN_SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${VULKAN_SHADER_OUT_DIR}")

function(yacut_compile_vulkan_shader INPUT_FILE VAR_NAME OUT_HEADER)
  set(IN_PATH "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${INPUT_FILE}")
  set(OUT_PATH "${VULKAN_SHADER_OUT_DIR}/${OUT_HEADER}")
  set(EXTRA_FLAGS ${ARGN})
  add_custom_command(
    OUTPUT "${OUT_PATH}"
    COMMAND "${YACUT_GLSLANG_VALIDATOR}" -V --target-env vulkan1.1 --target-env spirv1.3 ${EXTRA_FLAGS} --vn "${VAR_NAME}" -o "${OUT_PATH}" "${IN_PATH}"
    DEPENDS "${IN_PATH}"
    COMMENT "Compiling Vulkan GLSL shader ${INPUT_FILE} -> ${OUT_HEADER}"
    VERBATIM
  )
  set(GENERATED_SHADER_HEADERS ${GENERATED_SHADER_HEADERS} "${OUT_PATH}" PARENT_SCOPE)
endfunction()

set(GENERATED_SHADER_HEADERS "")
yacut_compile_vulkan_shader(color_convert.vert          kSpvColorConvertVert      color_convert_vert_spv.hpp)
yacut_compile_vulkan_shader(color_convert_nv12.frag     kSpvColorConvertNv12Frag  color_convert_nv12_frag_spv.hpp)
yacut_compile_vulkan_shader(color_convert_yuv420p.frag  kSpvColorConvertYuvFrag   color_convert_yuv420p_frag_spv.hpp)
yacut_compile_vulkan_shader(color_convert_yuva.frag     kSpvColorConvertYuvaFrag  color_convert_yuva_frag_spv.hpp)
yacut_compile_vulkan_shader(color_convert_rgb.frag      kSpvColorConvertRgbFrag   color_convert_rgb_frag_spv.hpp)
yacut_compile_vulkan_shader(compose.vert                kSpvComposeVert           compose_vert_spv.hpp)
yacut_compile_vulkan_shader(compose.frag                kSpvComposeFrag           compose_frag_spv.hpp)
yacut_compile_vulkan_shader(compose_blend.frag          kSpvComposeBlendFrag      compose_blend_frag_spv.hpp)
yacut_compile_vulkan_shader(present.vert                kSpvPresentVert           present_vert_spv.hpp)
yacut_compile_vulkan_shader(present.frag                kSpvPresentFrag           present_frag_spv.hpp)
yacut_compile_vulkan_shader(custom_fullscreen.vert      kSpvCustomFullscreenVert  custom_fullscreen_vert_spv.hpp)
yacut_compile_vulkan_shader(readback.comp               kSpvReadbackU8Comp        readback_u8_comp_spv.hpp    -DREADBACK_MODE=0)
yacut_compile_vulkan_shader(readback.comp               kSpvReadbackNv12Comp      readback_nv12_comp_spv.hpp  -DREADBACK_MODE=1)
yacut_compile_vulkan_shader(readback.comp               kSpvReadbackP010Comp      readback_p010_comp_spv.hpp  -DREADBACK_MODE=2)
yacut_compile_vulkan_shader(mask_apply.frag             kSpvMaskApplyFrag         mask_apply_frag_spv.hpp)
yacut_compile_vulkan_shader(color_grade.frag            kSpvColorGradeFrag        color_grade_frag_spv.hpp)
yacut_compile_vulkan_shader(clahe_hist.comp             kSpvClaheHistComp         clahe_hist_comp_spv.hpp)
yacut_compile_vulkan_shader(clahe_cdf.comp              kSpvClaheCdfComp          clahe_cdf_comp_spv.hpp)
yacut_compile_vulkan_shader(clahe_apply.frag            kSpvClaheApplyFrag        clahe_apply_frag_spv.hpp)

add_library(yacut_platform_vulkan STATIC
  vulkan_loader.cpp
  vulkan_gpu_context.cpp
  vulkan_resources.cpp
  vulkan_upload_pool.cpp
  vulkan_external_memory.cpp
  vulkan_readback.cpp
  vulkan_renderer.cpp
  vulkan_color_convert_renderer.cpp
  vulkan_color_grade_renderer.cpp
  vulkan_clahe_renderer.cpp
  vulkan_compositor_renderer.cpp
  vulkan_custom_shader_renderer.cpp
  vulkan_swapchain.cpp
  vulkan_mask_renderer.cpp
  vulkan_vector_renderer.cpp
  ${GENERATED_SHADER_HEADERS}
)

add_library(yacut::platform_vulkan ALIAS yacut_platform_vulkan)

target_include_directories(yacut_platform_vulkan
  PUBLIC  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  PRIVATE "${VULKAN_SHADER_OUT_DIR}"
)
target_include_directories(yacut_platform_vulkan SYSTEM PRIVATE ${_YACUT_VULKAN_INC_DIRS})
target_compile_definitions(yacut_platform_vulkan PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(yacut_platform_vulkan
  PUBLIC  yacut::core yacut::hal
  PRIVATE ${CMAKE_DL_LIBS} yacut_vector yacut_skia
)
yacut_set_project_options(yacut_platform_vulkan)
