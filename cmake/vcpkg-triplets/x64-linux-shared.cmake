# 以共享库方式构建 OpenColorIO 及其依赖（CI / 发布构建使用）。
#
# vcpkg 默认的 x64-linux triplet 是静态链接，会把 libexpat.a / libminizip-ng.a 的
# 符号直接展开进 libyacut.so，与以下两处已有实现发生多重定义冲突：
#   1. mz_zip_*  —— 项目自带的 third_party/miniz/libyacut_miniz.a
#   2. XML_*     —— Skia 预编译产物 libyacut_skia.a 中烘焙的 expat
# 其中 miniz 冲突无法用符号隐藏规避，因此必须改为共享库链接。
#
# 注意：必须显式声明 VCPKG_CMAKE_SYSTEM_NAME，否则 vcpkg 见到 VCPKG_CRT_LINKAGE
# 会按 Windows 处理并报 "Use of Visual Studio's Developer Prompt is unsupported
# on non-Windows hosts"。
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)
