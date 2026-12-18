# YACut 内部分层：
#   core     平台无关核心：时间映射、流运行时、调度与同步，不含任何平台 SDK 头文件
#   effect   动态特效/转场资源包（.yafx）：Manifest 解析、SPIR-V 门禁、包缓存与 Uniform 求值
#   hal      平台抽象接口：解码/渲染/音频/编码等纯虚接口与描述结构，仅头文件
#   ffmpeg   容器读写与软解码：唯一允许引用 libav 的子树，缺失时整体跳过
#   pipeline 具体阶段实现：连接 core 的 Stage 契约与 hal 的编解码接口
#   platform 平台后端：macOS / Windows / iOS / Android / 通用 CPU 后端实现，单向依赖 core + hal
#   editor   草稿 -> 播放器门面：装配解码链、合成与播控（顶层汇总 core / hal / pipeline / ffmpeg / platform_common）
add_subdirectory(core)
add_subdirectory(effect)
add_subdirectory(hal)
add_subdirectory(ffmpeg)
add_subdirectory(pipeline)
add_subdirectory(platform)
add_subdirectory(editor)
