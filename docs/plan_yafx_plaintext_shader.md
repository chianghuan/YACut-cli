# 并行执行计划 C：`.yafx` 明文 Shader（内置 `glslang + SPIRV-Cross` 编译、自动反射与 CLI）实现规范

> **状态**：执行规范定稿（Swarm 并行任务 C）  
> **关联文档**：[effect_package_design.md](./effect_package_design.md) · [next_priorities.md](./next_priorities.md) (`P0-2`) · [fframes_and_skia_vector_research.md](./fframes_and_skia_vector_research.md)

---

## 1. 任务目标与并行隔离红线（File Ownership）

**核心目标**：在 `yacut_effect` 内静态集成纯 CMake 裁剪版 Khronos `glslang` 与 `SPIRV-Cross` 源码，使 `.yafx`（ZIP 归档与未打包开发裸目录，同时兼容 `manifest.json` 与 `package.json`）原生支持直接加载明文 GLSL Shader（Full GLSL 450 与 AI 极简 Body-Only 双模式），在包加载期内存自动完成 `GLSL → SPIR-V 1.3 → 安全门禁校验 → 自动反射 std140 UniformBufferLayout → 转译 MSL 2.3`，同时提供纯内存构造 API `EffectPackage::compile_inline(...)` 以及零外部工具依赖的 `yacut effect check` / `yacut effect pack` CLI 子命令。

### Swarm 三路并行文件边界契约（严禁越界）

- **本任务独占修改 / 新增范围**：
  - `third_party/spirv_cross/*`（新增极简源码构建）
  - `third_party/glslang/*`（新增极简前端源码构建）
  - `src/yacut/effect/*`（新增 `shader_compiler.{hpp,cpp}`；扩展 `effect_manifest.{hpp,cpp}`、`effect_package.{hpp,cpp}`、`spirv_validator.{hpp,cpp}`、`CMakeLists.txt`）
  - `src/yacut/cli/cmd_effect.cpp`（新增）及 `src/yacut/cli/` 子命令分发注册
  - `tests/unit/shader_compiler_test.cpp`（新增）
- **严禁触碰（归属任务 A / 任务 B）**：
  - **严禁修改 `src/yacut/draft/*`**（避免与任务 A 冲突；草稿 JSON `inline_effect` 待三路合入后以薄胶水对接本任务暴露的 `EffectPackage::compile_inline()`）；
  - 严禁修改 `src/yacut/core/*`、`src/yacut/hal/*`、`src/yacut/platform/*`、`src/yacut/editor/*`、`src/yacut/pipeline/*`、`src/yacut/text/*`。
- **共享薄胶水文件操作约定（仅追加条目，不触碰 `thorvg` 或其它行）**：
  - 根 `CMakeLists.txt`、`src/yacut/CMakeLists.txt`（`YACUT_STATIC_EXPORT_TARGETS`）、`cmake/Packaging.cmake`、`scripts/package/generate-notices.py`：仅追加 `spirv_cross` 与 `glslang` 子目录/静态导出目标与 Apache-2.0 / BSD-3-Clause 许可证声明。

---

## 2. 第三方库精简源码内置规范（纯 CMake 六端直编）

1. **`third_party/spirv_cross/`（静态目标 `yacut_spirv_cross`，Apache-2.0）**：
   - 仅提取并编译核心反射与 MSL 转译所需的最小源文件集：`spirv_cross.cpp`、`spirv_parser.cpp`、`spirv_cross_parsed_ir.cpp`、`spirv_cfg.cpp`、`spirv_glsl.cpp`、`spirv_msl.cpp`、`spirv_cross_util.cpp`（及对应头文件与 `LICENSE`）；
   - 开启异常模式（在 `shader_compiler.cpp` 内部 `try/catch (const spirv_cross::CompilerError&)` 转换为 `core::Expected` 结构化错误，绝不向外层抛异常），编译选项加 `-w` / `/W0` 并调用 `yacut_apply_sanitizers(yacut_spirv_cross)`。
2. **`third_party/glslang/`（静态目标 `yacut_glslang`，BSD-3-Clause / Apache-2.0）**：
   - 锁定 Khronos `glslang` 稳定版本源码，仅编译 **GLSL → SPIR-V 前端最小静态库**（`MachineIndependent`、`GenericCodeGen`、`OSDependent` Unix/Win 平台桩、`SPIRV/GlslangToSpv.cpp` + `Logger.cpp` + `SpvBuilder.cpp` + `SpvTools.cpp`(空/关闭外部 opt) + `InReadableOrder.cpp` + `doc.cpp` + `disassemble.cpp`）；
   - **彻底剔除**：HLSL 前端、`SPIRV-Tools` 庞大外部优化器依赖、全部命令行可执行工具（`glslangValidator` / `spirv-remap`）与测试目录；
   - `PRIVATE` 链接入 `yacut_effect`，对外公共 SDK 头文件 **零 glslang / SPIRV-Cross 符号与头文件泄漏**。

---

## 3. 核心架构与模块规格（100% 零改动接入下游 GPU 渲染器）

下游 `EffectGpuCache`、`MetalCustomShaderRenderer`、`VulkanCustomShaderRenderer`、`LuaEffectParamEvaluator`、`EffectOp` 与 `TransitionOp` 均只消费 `EffectPackage` 中的 `ShaderArtifact { vulkan_spv, metal_msl, ... }` 与 `EffectManifest::shader_uniform_buffer()`。本任务在 **`EffectPackage` 加载组装层** 完成全部明文编译与反射，使明文包在加载完成后与离线预编译包 **100% 同构**。

### 3.1 `src/yacut/effect/shader_compiler.{hpp,cpp}`
1. **双语法输入支持**：
   - **Full GLSL 450 模式**：源码去除前导空白/注释后以 `#version` 开头（与 `tests/data/packages/*_src/shaders/*.frag` 完全兼容）。编译目标严格锁定：`EShLangFragment`、GLSL 450、`EShClientVulkan` (`EShTargetVulkan_1_1`)、`EShTargetSpv_1_3`（与 `tools/pack_yafx.py` 完全一致）。
   - **AI Body-Only 极简模板模式**：源码不含 `#version`（作者仅编写辅助函数与 `vec4 effect_main(vec2 uv)`）：
     - 编译器根据传入的 `params[]` 与 `textures[]` 自动生成前置头：`#version 450`、`layout(location = 0) in vec2 v_uv;`、`layout(location = 0) out vec4 out_color;`、严格遵守 `std140` 对齐的 `layout(set = 0, binding = 0, std140) uniform Params { float u_progress; float u_duration_sec; vec2 u_resolution; float u_aspect; /* 用户 params... */ };`、各 `sampler2D` 绑定声明，并在末尾追加 `void main() { out_color = effect_main(v_uv); }`；
     - **行号精准回映**：通过 `#line 1` 指令或解析 `glslang` `getInfoLog()` 行号减去前置头行数，输出精确指向用户源码行的结构化诊断 `ShaderCompileDiagnostic { std::string shader_name; int line; int column; std::string message; }`。
2. **SPIR-V 安全门禁与防死循环护栏**：
   - 编译产出的 SPIR-V 必须通过 `validate_spirv_binary()`（Magic、Version ≤ 1.3、Capability 白名单 `{Matrix, Shader, Sampled1D, Image1D}`、零 `OpExtension`、UBO ≤ 16 KB、纹理槽 ≤ 8）；
   - 在 `spirv_validator` 中补充 **SPIR-V 二进制最大词数上限**（如 `<= 65,536 words`，防止超大展开炸弹）。
3. **`SPIRV-Cross` 自动反射与 MSL 2.3 转译**：
   - 使用 `spirv_cross::CompilerMSL`：配置 `msl_version = make_msl_version(2, 3)`、开启显式资源槽位绑定（UBO `buffer(0)`，采样纹理按 GLSL `binding = k` 1:1 映射至 Metal `texture(k)` + `sampler(k)`，入口函数 `main` 重命名为 `entry_point` 默认 `"frag_main"`，与 `tools/pack_yafx.py` 及 `metal_custom_shader_renderer.mm` 契约严格对齐！）；
   - **自动反射 `UniformBufferLayout`**：解析 `uniform_buffers`（`binding == 0`）的所有成员 `name`、`type`（映射至 `UniformFieldType`）、`offset`、`size`，自动标记 `u_progress / u_duration_sec / u_resolution / u_aspect` 为 `is_system = true`，并将总 `size_bytes` 向上按 **16 字节对齐**（满足 Metal 结构体 `setFragmentBytes` 长度硬校验，对齐 `pack_yafx.py` 规则！）；
   - **纹理槽校验与默认推导**：若 `manifest` 显式声明了 `textures[]`，校验 Shader 实际采样的 `binding` 在声明表中存在且无冲突；若极简包省略了 `textures[]`，按反射出的 `sampled_images` 自动补齐（`binding == 1` 或名为 `u_input`/`u_tex_a` 默认绑 `TextureSource::input_a`；`EffectKind::transition` 下 `binding == 2` 或 `u_tex_b` 默认绑 `TextureSource::input_b`）。

### 3.2 `EffectManifest` 与 `EffectPackage` 明文直读扩展
1. **`EffectShaderEntry` 扩展（`effect_manifest.hpp`）**：
   - 新增 `std::string glsl;`（包内相对文件路径，如 `"shaders/main.frag"`）与 `std::string glsl_source;`（JSON 内联明文字符串）；
   - `EffectShaderEntry::empty()` 更新为同时检查 `glsl.empty() && glsl_source.empty()`；
   - 当某 Shader 提供了 `glsl` 或 `glsl_source` 时，允许 `manifest.json` 省略 `uniform_buffer`（加载期由编译器反射回填）；
   - **兼容开发期裸目录 `package.json`**：`assemble_package()` 优先读取 `"manifest.json"`，若不存在则回退读取 `"package.json"`（并兼容 `entry_shader` 为命名字符串引用 `shaders[entry_shader]` 的源码期语法，如 `glow_burn_wipe_src/package.json`！），使 `tests/data/packages/*_src/` 裸目录无需任何改动即可直接作为有效特效包加载运行！
2. **双轨加载优先级与确定性 `sha256`（`effect_package.cpp`）**：
   - 若 Shader 条目已同时具备预编译 `vulkan_spv`、`metal_msl`（或当前 Apple 平台匹配的 `.metallib`）且 `uniform_buffer.size_bytes > 0`：**0 编译开销直通现有预编译快路径**；
   - 否则读取明文 `glsl` 文件或 `glsl_source` 字符串，调用 `compile_glsl_shader()` 原地补齐缺失的 `vulkan_spv`、`metal_msl` 与反射 `UniformBufferLayout`；
   - `collect_shader_hash_views()` 将明文 `glsl` / `glsl_source` 纳入包内容 `sha256` 计算，确保明文改动即时失效旧缓存、未改动时跨会话 O(1) 命中 `EffectPackageRegistry`。
3. **纯内存内联编译接口（为 SDK 与后续草稿 `inline_effect` 预留）**：
   - 在 `effect_package.hpp` 暴露 `InlineEffectSpec` 与 `core::Expected<EffectPackage> compile_inline_effect_package(const InlineEffectSpec& spec, std::vector<ShaderCompileDiagnostic>* diagnostics = nullptr)`。

### 3.3 CLI 子命令 `yacut effect`（`src/yacut/cli/cmd_effect.cpp`）
- **`yacut effect check <path> [--json]`**：
  - 支持传入 `.yafx` 文件、裸目录（含 `manifest.json` 或 `package.json`）或单个 `.frag` 文件；
  - 执行完整 Manifest 解析 + GLSL 编译 + SPIR-V 门禁校验 + MSL 转译 + Lua 语法预检；成功时输出包 ID、Kind、各 Pass 反射出的 Uniform 偏移表与纹理槽，失败时返回非零退出码并在 `--json` 中输出精确 `{ shader, line, column, message }` 数组。
- **`yacut effect pack <src_dir> -o <out.yafx> [--mode precompiled|source] [--json]`**：
  - 零 Python、零外部 `glslangValidator`/`spirv-cross` 依赖，使用内置 `shader_compiler` + `miniz` 写出确定性（固定 ZIP 时间戳与字典序条目）`.yafx` 包：
    - `--mode precompiled`（默认）：将编译好的 `.spv`、转译好的 `.metal` 与填入反射 `uniform_buffer` 的规范化 `manifest.json` 打包入 `.yafx`（运行时 0ms 加载）；
    - `--mode source`：仅打包明文 `.frag`、Lua 脚本、素材与精简 `manifest.json`（包体积最小、可读可二次编辑，加载期由内置编译器即时编译）。

---

## 4. 分步执行与验收清单

1. **Step 1（内置 `spirv_cross` + `glslang`）**：落盘 `third_party/spirv_cross/` 与 `third_party/glslang/` CMake 构建，确认零警告静态编译通过且导出符号与许可证配置干净；
2. **Step 2（实现 `shader_compiler`）**：实现 Full GLSL 450 + Body-Only 拼接编译、行号回映、SPIR-V 门禁、MSL 2.3 转译与 `std140` 16B 对齐反射；
3. **Step 3（打通 `EffectManifest` / `EffectPackage` 明文直读与 `compile_inline`）**：支持 `glsl` / `glsl_source`、`package.json` 裸目录直读与可选省略 `uniform_buffer`；
4. **Step 4（落地 `yacut effect check / pack` CLI）**：在 `src/yacut/cli/` 注册 `effect` 子命令并支持 `--json` 结构化输出；
5. **Step 5（单测与真 GPU 渲染对账）**：
   - 新增 `tests/unit/shader_compiler_test.cpp`：
     1. **真包零打包直读对账**：直接调用 `load_effect_package("tests/data/packages/burn_wipe_lua_src")` 与 `load_effect_package("tests/data/packages/glow_burn_wipe_src")`（多 Pass 裸源码目录！），验证反射出的 `UniformBufferLayout` 与离线 `burn_wipe_lua.yafx` / `glow_burn_wipe.yafx` 完全一致，并在 GPU `CustomShaderRenderer` 上实跑渲染比对像素误差 `< 1e-3`；
     2. **Body-Only 简写与错误行号映射测试**：测试 `vec4 effect_main(vec2 uv)` 正常渲染，以及故意在第 3 行写语法错误时返回的 `diagnostic.line == 3`；
     3. **安全门禁拦截测试**：测试 `float64` / 非法扩展 / 超 16KB UBO / 超 8 路纹理被精准拦截；
     4. **CLI `yacut effect check` & `yacut effect pack`（`precompiled` 与 `source` 双模式）往返加载测试**；
   - 全量运行 `ctest --output-on-failure` 确保 100% 通过，在独立分支提交清晰 Commit。
