# 鸿蒙（OpenHarmony / HarmonyOS NEXT）平台后端预留目录（AVCodec Kit / Image Kit / OHAudio / Vulkan-GLES）。

add_library(yacut_platform_ohos INTERFACE)
add_library(yacut::platform_ohos ALIAS yacut_platform_ohos)
target_link_libraries(yacut_platform_ohos INTERFACE yacut::platform_common)
