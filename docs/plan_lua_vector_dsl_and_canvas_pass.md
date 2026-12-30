# 并行执行计划 1（Wave 1 Track A）：Lua 5.4 双模矢量/程序化画笔 DSL、`yacut::vector` 扩展与 `.yafx` `CanvasPass` / 多端口求值规范

> **状态**：执行规范定稿（Wave 1 并行轨道 A — 归属 `dsl-author`）  
> **涵盖里程碑**：Milestone 3（Lua `svg.*`/`canvas.*`/`anim.*`/`text.*` 四大模块、内置程序化画笔与 `CanvasPass`）+ Milestone 4 下半部（`.yafx` `outputs[]` / `exports{}` 多端口声明与求值）  
> **关联文档**：[fframes_and_skia_vector_research.md](./fframes_and_skia_vector_research.md) · [plan_skia_vector_backend.md](./plan_skia_vector_backend.md) · [plan_yafx_plaintext_shader.md](./plan_yafx_plaintext_shader.md) · [plan_draft_generator_and_multi_outlet_ir.md](./plan_draft_generator_and_multi_outlet_ir.md) · [plan_editor_generator_and_multi_outlet_e2e.md](./plan_editor_generator_and_multi_outlet_e2e.md)

---

## 1. 任务目标与并行隔离红线（File Ownership）

**核心目标**：
1. 在 `src/yacut/CMakeLists.txt` 与 `src/yacut/effect/CMakeLists.txt` 建立 **100% 无环（Acyclic）拓扑链接序** `core <- hal <- vector <- text <- effect`；
2. 扩展 `src/yacut/vector/`（对外公共头 **零 `<Sk*.h>` 暴露**）：补齐 SVG Path 几何测量（`SkPathMeasure`）、描边裁剪与虚线（`SkTrimPathEffect` / `SkDashPathEffect`）、**三大一等公民内置程序化画笔**（`SkRuntimeEffect` SkSL 自动反射与 SHA-256 编译缓存、`SkShaders::MakeFractalNoise / MakeTurbulence` 程序化噪波、支持 `> 1.0` 线性 HDR 的 Linear/Radial/Sweep 渐变）、阴影/高斯模糊、裁剪栈、`SkTextBlob` 精确定位字形簇直绘（含 `COLRv0/v1` 彩色字形自动分流）以及声明式 SVG `trim` / `#id` 属性覆写辅助器；
3. 扩展 `src/yacut/effect/`：支持 `EffectManifest` / `InlineEffectSpec` 的多输出端口 `outputs[]`、固有设计画框 `view_box`、内嵌 `svgs{}`、结构化只读 JSON 参数（`"type": "json"` 映射为 Lua 深冻结只读代理表）、允许无 `entry_shader` 的纯 Lua `generator` / `CanvasPass` 包；扩展 `PassDispatch`（`PassKind::vector_canvas`，严守 0 上游 GPU 纹理输入）与 `EffectEvalPlan::exports`；并在 `LuaEffectParamEvaluator` 内完整落地 **`svg.*`、`canvas.*`、`anim.*`、`text.*` 四大双模 DSL 模块** 与分级沙箱配额。

### Wave 1 双轨并行文件边界契约（严禁越界）

- **本轨道（`dsl-author`）独占修改 / 新增范围**：
  - `src/yacut/CMakeLists.txt`（仅调整 `add_subdirectory` 拓扑顺序为 `core -> hal -> vector -> text -> effect`）
  - `src/yacut/vector/*`（扩展既有文件并新增 `vector_path.{hpp,cpp}`、`vector_shader.{hpp,cpp}`、`vector_text.{hpp,cpp}` 等模块）
  - `src/yacut/effect/*`（扩展 `CMakeLists.txt`、`effect_manifest.{hpp,cpp}`、`effect_package.{hpp,cpp}`、`effect_evaluator.{hpp,cpp}`、`lua_effect_evaluator.{hpp,cpp}`，并按职责拆分 `lua_dsl_anim.{hpp,cpp}`、`lua_dsl_svg.{hpp,cpp}`、`lua_dsl_canvas.{hpp,cpp}`、`lua_dsl_text.{hpp,cpp}`）
  - `tests/unit/lua_vector_dsl_test.cpp`（新增）
- **严禁触碰（归属 Wave 1 Track B `draft-ir-author` 或 Wave 2 `editor-author`）**：
  - **严禁修改 `src/yacut/core/*`**（含 `anim_track.hpp` 的 `core::AnimValueType` 枚举！见 §3.1 无冲突 JSON 参数方案）；
  - **严禁修改 `src/yacut/draft/*`、`docs/schema/draft.v1.schema.json`**；
  - **严禁修改 `src/yacut/editor/*`、`src/yacut/cli/*`、`src/yacut/hal/*`、`src/yacut/platform/*`、`third_party/*`**。
- **唯一共享文件零冲突锚点约定（`tests/CMakeLists.txt`）**：
  - Track B（`draft-ir-author`）固定在 `tests/CMakeLists.txt` 第 32 行 `unit/draft_validator_test.cpp` 之后插入测试源文件；
  - **本轨道（`dsl-author`）固定在 `tests/CMakeLists.txt` 第 56 行 `unit/subtitle_codec_test.cpp` 之后**追加 `unit/lua_vector_dsl_test.cpp`（并在第 59 行 `target_link_libraries(yacut_unit_tests PRIVATE ...)` 中追加 `yacut::vector`），两处修改相距 > 20 行，Git 三路合并 **100% 零冲突**。

---

## 2. 无环 CMake 链接铁律与 `src/yacut/vector/` 几何/程序化画笔规格

### 2.1 无环 CMake 拓扑序（CRITICAL Acyclic Link Rule）

**现状核查**：`src/yacut/text/CMakeLists.txt:34` **已经**声明了 `target_link_libraries(yacut_text PRIVATE ... yacut_vector)`（供 `glyph_raster_cache.cpp` 调用 `yacut::vector::rasterize_colr_glyph`）。
- **红线**：`yacut_vector` **绝对禁止** 反向链接 `yacut_text`（否则产生 `yacut_vector <-> yacut_text` 静态库循环依赖，在 Linux/Android/MinGW GNU `ld` 单遍链接与 CMake target 图下直接报错）！
- **正解**：
  1. 将 `src/yacut/CMakeLists.txt:17-25` 的子目录顺序调整为严格拓扑序：
     ```cmake
     add_subdirectory(core)
     add_subdirectory(hal)
     add_subdirectory(vector)
     add_subdirectory(text)
     add_subdirectory(effect)
     add_subdirectory(ffmpeg)
     add_subdirectory(pipeline)
     add_subdirectory(platform)
     add_subdirectory(editor)
     ```
  2. 在 `src/yacut/effect/CMakeLists.txt` 中让 `yacut_effect` 以 `PRIVATE` 方式同时链接 `yacut_vector` 与 `yacut_text`：
     ```cmake
     target_link_libraries(yacut_effect
       PUBLIC
         yacut::core
       PRIVATE
         yacut_vector
         yacut_text
         yacut_miniz
         yacut_lua54
         yacut_glslang
         yacut_spirv_cross
     )
     ```
  3. 依赖有向无环图严格为：`core <- hal <- vector <- text <- effect`，在 Apple `ld`、MSVC `link.exe`、GNU `ld` / `lld` 六端 100% 零循环、一次单遍解析通过；而文字排版结果到 Skia 字形簇绘制的数据桥接，通过 `yacut::vector` 定义纯 POD 字形输入结构（`VectorGlyphRun`），由上层 `yacut_effect`（`lua_dsl_text.cpp`）把 `yacut::text::CachedTextLayout` 的字形坐标填入 `VectorGlyphRun` 喂给 `VectorSceneBuilder::draw_glyph_run()`。

### 2.2 路径几何测量、裁剪与虚线（`src/yacut/vector/vector_path.{hpp,cpp}`）

所有公开头文件 **零 `<Sk*.h>` 暴露**，底层使用 `SkParsePath::FromSVGString`、`SkPathMeasure`、`SkTrimPathEffect` 与 `SkDashPathEffect`：

```cpp
namespace yacut::vector {

struct VectorPosTan {
  float x = 0.0F;
  float y = 0.0F;
  float degrees = 0.0F;  // atan2(tan.y, tan.x) * 180 / pi，顺时针角度制（与 rotate_degrees 一致）
};

struct VectorTrimSpec {
  float start = 0.0F;   // [0, 1]
  float end = 1.0F;     // [0, 1]
  float offset = 0.0F;  // 相位偏移（单位为归一化弧长比例，如 0.25 表示整体顺延 25%）
};

class YACUT_API VectorPath {
 public:
  VectorPath() = default;
  ~VectorPath() = default;

  static core::Expected<VectorPath> from_svg_string(std::string_view svg_path_d);

  bool valid() const noexcept;
  float total_length() const noexcept;
  VectorRect tight_bounds() const noexcept;

  // progress ∈ [0, 1]（自动 clamp 到 [0, 1]）：支持多子轮廓（multi-contour）总弧长累加寻址；
  // 空路径或零长路径返回 std::nullopt。
  std::optional<VectorPosTan> pos_tan(float progress) const noexcept;

  struct Impl;
  const std::shared_ptr<const Impl>& impl() const noexcept { return impl_; }

 private:
  explicit VectorPath(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> impl_;
};

}  // namespace yacut::vector
```

- **多轮廓 `pos_tan` 细节**：构造 `VectorPath::Impl` 时用 `SkPathMeasure` 遍历全部 contour，预缓存每段 contour 的长度与总长度 `total_length`（线程安全只读！），`pos_tan(p)` 按 `target_dist = clamp(p, 0, 1) * total_length` 定位对应 contour 调用 `getPosTan()`，避免每次查询重建 `SkContourMeasure`；
- **`SkTrimPathEffect` 相位回绕细节**：当 `trim` 有效时，令 `s = fract(start + offset)`、`e = fract(end + offset)`（注意处理 `end - start >= 1.0` 特判为完整路径，`abs(end - start) <= 1e-6` 特判为空路径跳过绘制）；若回绕后 `s < e` 使用 `SkTrimPathEffect::Make(s, e, SkTrimPathEffect::Mode::kNormal)`，若 `s > e`（跨越闭合起点）使用 `SkTrimPathEffect::Make(e, s, SkTrimPathEffect::Mode::kInverted)`；
- **虚线叠加顺序**：当同时指定 `trim` 与 `stroke_dasharray`（`SkDashPathEffect::Make(intervals, count, dash_offset)`；若奇数个元素按 SVG 规范自动重复一次凑成偶数）时，通过 `SkPathEffect::MakeCompose(dash_effect, trim_effect)` 先裁剪弧段再铺设虚线。

### 2.3 一等公民内置程序化特效画笔（`src/yacut/vector/vector_shader.{hpp,cpp}`）

`libyacut_skia.a` 已完整编入 SkSL 运行时编译器（`SkRuntimeEffect`）、Perlin 噪波（`SkPerlinNoiseShader`）与三种渐变（`SkGradientShader`），**二进制净增 0 字节**。通过统一 Pimpl 句柄 `VectorShader` 暴露并挂载至 `VectorPaint::shader`：

```cpp
namespace yacut::vector {

enum class VectorTileMode : std::uint8_t {
  clamp = 0,
  repeat = 1,
  mirror = 2,
  decal = 3,
};

enum class VectorNoiseKind : std::uint8_t {
  fractal = 0,     // SkShaders::MakeFractalNoise
  turbulence = 1,  // SkShaders::MakeTurbulence
};

struct VectorNoiseOptions {
  VectorNoiseKind kind = VectorNoiseKind::fractal;
  float freq_x = 0.02F;
  float freq_y = 0.02F;
  int octaves = 4;        // 自动 clamp 至 [1, 16]
  float seed = 0.0F;
  int tile_width = 0;     // > 0 && tile_height > 0 时启用无缝平铺 SkISize
  int tile_height = 0;
};

struct VectorRadialGradient {
  float cx = 0.0F;
  float cy = 0.0F;
  float radius = 1.0F;
  VectorTileMode tile_mode = VectorTileMode::clamp;
  bool colors_are_linear = true;
  std::vector<VectorGradientStop> stops;
};

struct VectorSweepGradient {
  float cx = 0.0F;
  float cy = 0.0F;
  float start_angle_deg = 0.0F;
  float end_angle_deg = 360.0F;
  VectorTileMode tile_mode = VectorTileMode::clamp;
  bool colors_are_linear = true;
  std::vector<VectorGradientStop> stops;
};

// SkSL Uniform 动态绑定值（自动对照 SkRuntimeEffect::Uniform 反射表按名校验与转换）。
struct VectorSkslUniformValue {
  std::string name;
  // 支持标量/向量/矩阵 float 数组（1, 2, 3, 4, 9, 16 或数组元素）与 int 数组；
  // 若对应 SkSL uniform 带有 layout(color) (kColor_Flag) 且 is_srgb_color == true，
  // 自动将 sRGB 转换至线性扩展空间（> 1.0 HDR 浮点值绝不 clamp！）。
  std::vector<float> floats;
  std::vector<std::int32_t> ints;
  bool is_int = false;
  bool is_srgb_color = false;
};

class VectorShader;

struct VectorSkslChildBinding {
  std::string name;
  VectorShader shader;
};

class YACUT_API VectorShader {
 public:
  VectorShader() = default;
  ~VectorShader() = default;

  bool valid() const noexcept;

  // 1) SkSL 程序化画笔（SkRuntimeEffect::MakeForShader）：
  //    - 内置线程安全（std::mutex）按 SkSL 源码 SHA-256 索引的有界 LRU 编译缓存（默认上限 128 个）；
  //    - 按反射表自动匹配 uniforms 与嵌套 child shaders，缺失的数值 uniform 默认零初始化；
  //    - SkSL 语法错误或类型/维度不匹配时返回 ErrorCode::invalid_argument 并在 error_out 填入精确错误文本。
  static core::Expected<VectorShader> make_runtime_sksl(
      std::string_view sksl_source,
      std::span<const VectorSkslUniformValue> uniforms = {},
      std::span<const VectorSkslChildBinding> children = {},
      std::string* error_out = nullptr);

  // 2) Perlin 分形 / 湍流噪波画笔（SkShaders::MakeFractalNoise / MakeTurbulence）。
  static VectorShader make_noise(const VectorNoiseOptions& options);

  // 3) 支持 > 1.0 线性浮点 HDR 节点的三大渐变画笔。
  static VectorShader make_linear_gradient(const VectorLinearGradient& grad,
                                           VectorTileMode tile_mode = VectorTileMode::clamp,
                                           bool colors_are_linear = true);
  static VectorShader make_radial_gradient(const VectorRadialGradient& grad);
  static VectorShader make_sweep_gradient(const VectorSweepGradient& grad);

  // 返回附加局部 2D 变换（translate / rotate / scale）后的派生画笔（SkShader::makeWithLocalMatrix）。
  VectorShader with_local_transform(float tx, float ty, float sx, float sy,
                                    float rotate_deg) const;

  struct Impl;
  const std::shared_ptr<const Impl>& impl() const noexcept { return impl_; }

 private:
  explicit VectorShader(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> impl_;
};

}  // namespace yacut::vector
```

### 2.4 阴影、模糊、裁剪栈、`SkTextBlob` 字形簇与声明式 SVG 覆写

1. **扩展 `VectorPaint` 与 `VectorSceneBuilder`（`src/yacut/vector/vector_scene.{hpp,cpp}`）**：
   - `VectorDropShadow { float dx = 0.0F; float dy = 0.0F; float blur_sigma = 0.0F; VectorColor4f color{}; bool color_is_linear = true; };` -> 映射 `SkImageFilters::DropShadow(dx, dy, sigma, sigma, ...)`；
   - `float blur_sigma = 0.0F;` -> 映射 `SkImageFilters::Blur(sigma, sigma, SkTileMode::kDecal)`（若同时设置 `blur_sigma` 与 `shadow`，先对图元做 `Blur` 再套 `DropShadow`）；
   - `std::optional<VectorTrimSpec> trim;`、`std::vector<float> stroke_dasharray;`、`float stroke_dashoffset = 0.0F;`、`VectorShader shader;`；
   - `VectorSceneBuilder` 新增：
     - `void save_layer(float opacity, core::BlendMode blend = core::BlendMode::source_over, float blur_sigma = 0.0F);`
     - `void skew(float sx, float sy);`
     - `void clip_rect(const VectorRect& rect, bool anti_alias = true);`
     - `void clip_round_rect(const VectorRect& rect, float rx, float ry, bool anti_alias = true);`
     - `void clip_path(const VectorPath& path, bool anti_alias = true);`
     - `void draw_oval(const VectorRect& rect, const VectorPaint& paint);`
     - `void draw_path(const VectorPath& path, const VectorPaint& paint);`
     - `void draw_glyph_run(const VectorGlyphRun& run, const VectorPaint& paint);`

2. **`SkTextBlob` 零偏差字形簇直绘（`src/yacut/vector/vector_text.{hpp,cpp}`）**：
   ```cpp
   struct VectorGlyphPos {
     std::uint16_t glyph_id = 0;
     float x = 0.0F;
     float y = 0.0F;
   };

   struct VectorGlyphRun {
     std::uint64_t face_cache_id = 0;
     std::span<const std::uint8_t> font_bytes{};
     std::uint32_t face_index = 0;
     std::span<const ColrVarAxis> var_axes{};
     float font_size = 32.0F;
     bool synthetic_bold = false;
     bool synthetic_italic = false;
     bool has_color_table = false;
     std::span<const VectorGlyphPos> glyphs{};
   };
   ```
   - **单色可缩放矢量字体快路径**（`!run.has_color_table`）：共享 `colr_glyph.cpp` 的线程安全 `SkTypeface` 缓存（注意：在 Linux/Android/OHOS 上 `SkFontMgr_New_Custom_Empty` 或 FreeType `SkFontMgr_New_Custom_Empty()` 构造内存 `SkTypeface`——请确认非 Apple/Win 平台引入 `#include "include/ports/SkFontMgr_empty.h"`，已在 `libyacut_skia.a` 中编入！），配置 `SkFont`（`Edging::kAntiAlias`、`setSubpixel(true)`、`setLinearMetrics(true)` 对齐 HarfBuzz `hb_ot_font_set_funcs` 无 Hinting 线性度量！`setEmbolden(run.synthetic_bold)`、`setSkewX(run.synthetic_italic ? -0.25F : 0.0F)`），通过 `SkTextBlobBuilder::allocRunPos(font, count)` 填入 `glyph_id` 与 `(x, y)`，单次 `canvas->drawTextBlob(blob, 0, 0, to_sk_paint(paint))` 完成 GPU 抗锯齿绘制；
   - **彩色 Emoji 分流路径**（`run.has_color_table`）：逐字形调用既有 `rasterize_colr_glyph()` 包装为 `SkImages::RasterFromPixmapCopy` 按 `(x + bearing_x, y - bearing_y)` 绘制，确保 `COLRv0/v1` / Apple `sbix` 在 `canvas:draw_text()` 中 100% 正常显色！

3. **声明式 SVG `trim` 与 `#id` 属性覆写辅助器（`src/yacut/vector/svg_style_inliner.{hpp,cpp}` & `svg_document.{hpp,cpp}`）**：
   ```cpp
   struct SvgNodeOverride {
     std::optional<std::string> fill;
     std::optional<std::string> stroke;
     std::optional<float> stroke_width;
     std::optional<float> opacity;
     std::optional<bool> visible;  // false -> display="none"
   };

   struct SvgStyleOverrides {
     float trim_start = 0.0F;
     float trim_end = 1.0F;
     float trim_offset = 0.0F;
     SvgNodeOverride global;
     // 键支持带或不带前导 '#'（如 "#arrow" 或 "arrow" 归一匹配元素 id="arrow"）。
     std::unordered_map<std::string, SvgNodeOverride> by_id;

     bool is_identity() const noexcept;
   };

   YACUT_API std::string apply_svg_style_overrides(std::string_view svg_xml,
                                                   const SvgStyleOverrides& overrides);
   ```
   - 先执行 `inline_svg_styles(svg_xml)` 拍平 `<style>`，再在流式 XML 标签重写中：
     - 按 `id` 命中 `by_id`（以及对几何图元 `<path>/<rect>/<circle>/<ellipse>/<line>/<polyline>/<polygon>` 应用 `global` 覆写），更新或注入对应 XML 属性（同时清理元素原有 `style="..."` 中同名属性以确保覆写必胜！）；
     - 当 `(trim_start != 0.0F || trim_end != 1.0F)` 时：在每个带描边的几何形状上对 `<path>` 计算 `VectorPath::from_svg_string(d)->total_length()`（对 `<line>/<rect>/<circle>/<ellipse>/<polyline>/<polygon>` 按标准解析周长公式计算弧长 $L$），换算对应的 `stroke-dasharray` 与 `stroke-dashoffset` 写入标签属性（因为 `SkSVGDOM` 原生支持 `stroke-dasharray` + `stroke-dashoffset`，而无需依赖 `SkSVGDOM` 未实现的 SVG2 `pathLength` 属性！这保证在 `SkSVGDOM` 上 100% 精确实现任意 SVG 贴纸的描边生长动画！）。

---

## 3. `src/yacut/effect/` 多输出端口、JSON 只读表与双模 Lua DSL 规格

### 3.1 `EffectManifest`、`InlineEffectSpec` 与无冲突 JSON 参数契约

1. **多输出端口 `outputs[]` 与固有尺寸 `view_box`（`effect_manifest.hpp` / `effect_package.hpp`）**：
   - 新增常量 `inline constexpr std::size_t kMaxEffectOutputs = 8U;`；
   - 新增结构 `struct EffectViewBox { std::uint32_t width = 0; std::uint32_t height = 0; bool valid() const noexcept { return width > 0U && height > 0U; } bool operator==(const EffectViewBox&) const noexcept = default; };`；
   - `EffectManifest` 与 `InlineEffectSpec` 同步新增：
     - `std::vector<std::string> outputs = {"final"};`（解析校验：非空数组、长度 `1..8`、每项非空且互不重复、禁止以 `"rt_"` 或 `"builtin:"` 开头或命名为 `"input_a"`/`"input_b"` 以免与内部源引用混淆；省略时默认 `{"final"}`）；
     - `std::optional<EffectViewBox> view_box;`（JSON 支持 `"view_box": [w, h]` 或 `{"width": w, "height": h}`，宽高须为正整数）；
   - `InlineEffectSpec` 新增 `std::unordered_map<std::string, std::string> svgs;`（键为包内安全相对路径或短名如 `"logo.svg"` -> 自动归一存入 `EffectPackage::assets` 并参与 `EffectPackage::sha256` 计算，使 Lua 脚本可通过 `svg.asset("logo.svg")` 或 `c:draw_svg_asset("logo.svg", ...)` 零磁盘 I/O 读取包内矢量素材！）。
2. **纯 Lua 生成器 / `CanvasPass` 包允许省略 `entry_shader`**：
   - 修改 `effect_manifest.cpp` 与 `effect_package.cpp`：当 `manifest.script.has_value()`（或 `InlineEffectSpec::script_source` 非空）时，允许 `entry_shader.empty() && shaders.empty()`（纯 `svg.*` / `canvas.*` 矢量特效包无需强塞假 GLSL 着色器！）；若无 `script`，仍严格要求至少存在有效 `entry_shader`。
3. **结构化 JSON 参数（`"type": "json"`）与零枚举冲突方案（CRITICAL）**：
   - **背景**：Track B 并行修改 `src/yacut/core/`，本轨道不触碰 `core::AnimValueType`。
   - **实现约定**：
     - 在 `EffectParamDecl` 新增 `bool is_json = false;`；
     - 当 `manifest.json` / `package.json` 参数声明 `"type": "json"` 时：置 `decl.type = core::AnimValueType::string; decl.is_json = true; decl.animatable = false;`，其 `"default"` 允许直接写任意 JSON 对象/数组/标量（内部经 `json.dump()` 规范化存为 `EvaluatedValue{std::string}`），`serialize_effect_manifest_json()` 反向输出 `"type": "json"` 与结构化 JSON `default`；
     - 同时在 `effect_manifest.cpp` 与 `shader_compiler.cpp` 所有 `switch (AnimValueType)` 补上防御性 `default:` 分支；
     - **Lua 5.4 深冻结只读代理表（必避 `#t` 与 `pairs(t)` 空表陷阱！）**：
       在 `LuaEffectParamEvaluator::push_params_table()` 中，当 `decl != nullptr && decl->is_json`（或未在 `manifest.params` 声明但以 `std::string` 传入且首尾为 `{...}` / `[...]` 的结构化 JSON 字符串，可通过辅助函数或 `decl->is_json` 判定：若 `decl != nullptr` 严格按 `decl->is_json` 判定；若 `manifest.params` 未声明同名参数但草稿传入了参数，保持原字符串并额外在沙箱开放纯函数 `anim.parse_json` 或 `json.decode(str)` 只读解析器以兼顾显式声明与自由解析！）：
       - 使用 `nlohmann::json::parse(str, nullptr, /*allow_exceptions=*/false)`（限制最大嵌套深度 `<= 32`）递归构建底层 Lua table，再递归包装只读代理表 `proxy`；
       - **Lua 5.4 代理表 Metatable 五元组铁律**：`proxy` 本身为空表，其 metatable **必须同时设置**：
         1. `__index = target`
         2. `__newindex = readonly_table_newindex`（抛错禁止篡改）
         3. `__len`：返回 `lua_rawlen(L, target)`（**若漏写 `__len`，Lua 中 `#p.series` 会读空代理表恒返 `0`！**）
         4. `__pairs`：返回遍历底层 `target` 的闭包迭代器（且若 `value` 为子表，早已在构建期替换为子 `proxy`；**若漏写 `__pairs`，`pairs(p.config)` 会恒为空！**）
         5. `__metatable = false`。

### 3.2 `PassDispatch`（`PassKind::vector_canvas`）与 `EffectEvalPlan::exports`

在 `src/yacut/effect/effect_evaluator.hpp` 扩展：

```cpp
enum class PassKind : std::uint8_t {
  custom_shader = 0,
  vector_canvas = 1,
};

struct PassDispatch {
  PassKind kind = PassKind::custom_shader;
  std::string shader_name;  // kind == custom_shader 时有效；为空表示 package.entry_shader
  // kind == vector_canvas 时有效：持有 yacut::vector::VectorScene::opaque_payload()，
  // 严守 0 上游 GPU 纹理输入（textures 恒为空）！
  std::shared_ptr<const void> vector_scene;
  float vector_source_width = 0.0F;
  float vector_source_height = 0.0F;

  float scale = 1.0F;
  std::string output = "final";
  std::vector<PassTextureBinding> textures;
  std::vector<std::byte> uniform_bytes;
};

struct PortExport {
  std::string port_name;   // 对应 manifest.outputs[i]，如 "final"、"mask"
  std::string source_ref;  // 合法值："final" | "rt_<name>" | "input_a" | "input_b"
};

struct EffectEvalPlan {
  std::vector<PassDispatch> passes;
  // 与 package.manifest.outputs 一一对齐（长度 == manifest.outputs.size()）；
  // 单输出包缺省为 { PortExport{"final", "final"} }。
  std::vector<PortExport> exports;
  std::vector<std::string> warnings;
};
```

- **多端口与 Pass 输出校验规则**：
  1. **直接返回 `VectorScene` / `<svg ...>` 字符串简写**：
     - 当 `eval(sys, params)` 直接返回 `svg.render(...)` / `canvas.render(...)` 产出的场景句柄，或直接返回以 `"<svg"`（跳过前导空白）开头的 XML 字符串时：自动生成单条 `PassDispatch { .kind = PassKind::vector_canvas, .vector_scene = ..., .output = "final" }`，且 `exports = {{"final", "final"}}`（若 `manifest.outputs.size() > 1` 而未提供 `exports` 则报 `invalid_argument`）。
  2. **多 Pass 表 `{ passes = { ... }, exports = { ... } }`**：
     - `passes[i]` 若包含 `canvas = <scene>`（或 `svg = "<svg ...>"`）字段，则为 `PassKind::vector_canvas`：禁止同时声明 `shader`、`uniforms` 或非空 `inputs`（违反时返回 `ErrorCode::invalid_argument`，严守 `VectorPass` 0 上游 GPU 纹理输入铁律！）；支持 `scale` 与 `output = "rt_<name>" | "final"`；
     - 当返回表**未显式提供 `exports`** 时：要求 `manifest.outputs.size() == 1`，保持既有行为（前 $N-1$ 个 Pass 输出 `"rt_<name>"`，最后一个 Pass 默认输出 `"final"`，`exports = {{manifest.outputs[0], "final"}}`）；
     - 当返回表**显式提供 `exports = { final = ..., mask = ... }`** 时：
       - 允许 `passes` 为空**仅当**所有 `exports` 均直接引用 `"input_a"` / `"input_b"`（零 Pass 透传）；否则 `1 <= passes.size() <= kMaxPassesPerEffect`；
       - 允许任意 Pass 输出 `"rt_<name>"` 或 `"final"`；
       - 严格按 `manifest.outputs` 声明顺序遍历每个 `port_name`，校验 `exports[port_name]` 必须存在且为以下之一：
         - `"final"` 或 `"rt_<name>"`：必须已被某个 Pass 作为 `output` 产出；
         - `"input_a"`：仅当 `manifest.kind == filter || manifest.kind == transition` 时合法（`generator` 无 `input_a`，报错拦截！）；
         - `"input_b"`：仅当 `manifest.kind == transition` 时合法。

### 3.3 分级沙箱配额与 `sys` 上下文增强（`lua_effect_evaluator.{hpp,cpp}`）

1. **`LuaSandboxConfig` 分级配额**：
   ```cpp
   struct LuaSandboxConfig {
     std::uint32_t max_instructions = 10000U;
     std::size_t max_memory_bytes = std::size_t{2} * 1024U * 1024U;
     // 当 manifest.kind == EffectKind::generator 或包内不含 entry_shader（CanvasPass 动效/图表）时启用的扩展配额；
     // 若调用方显式将 max_instructions / max_memory_bytes 设得更小（如单测沙箱内存炸弹测试设为 64 KiB / 500 条），
     // 则以显式更小上限为准（方便安全单测精确触发阈值）！
     std::uint32_t canvas_max_instructions = 100000U;
     std::size_t canvas_max_memory_bytes = std::size_t{8} * 1024U * 1024U;
     int gc_step_size_kb = 8;
     std::size_t max_cached_chunks = 64U;
     std::size_t max_cached_vector_items = 64U;
   };
   ```
   > **防既有单测回归注意**：检查 `tests/unit/lua_effect_evaluator_test.cpp`！既有测试会构造自定义小配额 `LuaSandboxConfig{.max_instructions = 200, ...}` 或小 `max_memory_bytes`。规则：仅当使用默认 `LuaSandboxConfig`（或 `allow_canvas_budget_upgrade = true` 且未显式压低上限）且目标包为 `EffectKind::generator` 或无 `entry_shader` / 使用了 `svg.*`/`canvas.*` 时，将当次求值的指令与内存软切换至 `100,000` / `8 MiB`，其余情况保持 `10,000` / `2 MiB` 100% 不变！
2. **`sys` 只读表扩展**：
   - 在既有 `progress`、`duration_sec`、`width`、`height`、`aspect` 基础上，新增 **`time_sec = progress * duration_sec`**（双精度秒），对齐 `fframes` / `Remotion` 时间心智；
3. **可选字体快照注入**：
   - 为 `LuaEffectParamEvaluator` 增加 `void set_font_snapshot(text::FontRegistrySnapshot fonts);`（以及在未显式注入时，首次调用 `text.*` / `c:draw_text()` 懒初始化一份全局只读默认 `FontRegistry(bundled_only)` + `register_bundled_default_fonts()` 快照，确保无头单测与 `yacut effect check` 100% 跨机确定性可用！）。

### 3.4 四大只读原生 Lua 模块完整 API 契约

所有 4 个模块（外加轻量只读 `json.decode(str)`）均在 `init_sandbox_vm_entry` 中以 `push_readonly_proxy` 冻结挂载至 `safe_stdlib`，脚本无法篡改任何模块函数，且跨帧无任何可变 Lua 状态泄漏：

#### 模块 1：`svg.*`（对标 `fframes::svgr!` 与子树静态缓存）
- `svg.render(xml_str)`：解析 SVG XML（自动执行 `<style>` CSS 选择器内联预展开）并录制为不可变 `VectorScene` userdata；XML 非法时触发 `luaL_error` 返回清晰错误；
- `svg.escape(str)`：将 `&` `<` `>` `"` `'` 分别转义为 `&amp;` `&lt;` `&gt;` `&quot;` `&#39;`，时间复杂度 $O(N)$；
- `svg.cache(key, xml_str_or_builder_fn)`：按 `(package_sha256, key)` 查 `Impl` 内有界 LRU 缓存（上限 `max_cached_vector_items`，仅存不可变 `VectorScene`，绝不存 Lua 闭包或 table！）；未命中时解析/调用并写入缓存，后续帧 $O(1)$ 零 XML 解析复用；
- `svg.asset(rel_path)`：从当前 `EffectPackage::assets` 读取包内 `.svg` 字节并按 `(package_sha256, rel_path)` 缓存为 `SvgDocument` / `VectorScene`。

#### 模块 2：`canvas.*`（对标 HTML5 Canvas2D + Skia 内置程序化特效画笔）
- `canvas.render([width, height,] function(c) ... end)`：
  - 省略 `width, height` 时默认使用当前 `manifest.view_box`（若有）否则 `(sys.width, sys.height)`；
  - 回调内在栈上驱动 `VectorSceneBuilder`，回调返回后立即 `finish()` 封装为不可变 `VectorScene` userdata（若脚本把 `c` 逃逸到回调外调用，检测到已 `finish` 立即安全报错，杜绝悬垂指针！）；
- `canvas.cache(key, width, height, function(c) ... end)`：按 `(package_sha256, key, width, height)` 缓存静态子画布 `VectorScene`，可通过 `c:draw_scene(cached_scene, x, y)` 跨帧零重算叠加；
- `canvas.path(svg_d)`：返回只读 `VectorPath` userdata，提供方法：
  - `path:length() -> number`
  - `path:pos_tan(progress) -> x, y, degrees`（三返回值，可直接 `local x, y, deg = curve:pos_tan(p)`！）
  - `path:bounds() -> { x, y, width, height }`
- **🌟 一等公民内置程序化画笔构造函数（直通 §2.3 `VectorShader`）**：
  1. `canvas.shader(sksl_code, uniforms_tbl [, children_tbl]) -> shader_ud`：
     - `uniforms_tbl` 支持数字、`{x, y}` / `{r, g, b, a}` 数组、`"#RRGGBBAA"` 颜色字符串（自动识别 `layout(color)` 或转换浮点）；
     - `children_tbl` 支持嵌套子 `shader_ud`（如把 `canvas.noise(...)` 或 `canvas.linear_gradient(...)` 作为子 shader 喂入自定义 SkSL 笔刷！）；
     - 支持 `:with_transform({ x, y, scale, scale_x, scale_y, rotate })` 返回派生局部矩阵画笔；
  2. `canvas.noise(opts_tbl) -> shader_ud`：
     - `opts_tbl`：`{ kind = "fractal" | "turbulence", freq = 0.03, freq_x = ..., freq_y = ..., octaves = 4, seed = 0, tile_w = 0, tile_h = 0 }`；
  3. `canvas.linear_gradient(x0, y0, x1, y1, stops [, opts]) -> shader_ud`
  4. `canvas.radial_gradient(cx, cy, r, stops [, opts]) -> shader_ud`
  5. `canvas.sweep_gradient(cx, cy, stops [, opts]) -> shader_ud`
     - `stops` 支持 `{ {0.0, "#38BDF8"}, {1.0, {2.5, 1.2, 4.0, 1.0}} }`（原生支持 `> 1.0` 线性浮点 HDR 超白节点！）；`opts` 支持 `{ tile = "clamp"|"repeat"|"mirror"|"decal", start_angle = 0, end_angle = 360 }`；
- **画布绘图上下文 `c` 方法集**：
  - `c:clear(color)`
  - `c:draw_rect({x, y, w, h}, style)`、`c:draw_rrect({x, y, w, h}, radius_or_rx_ry, style)`、`c:draw_circle(cx, cy, r, style)`、`c:draw_oval({x, y, w, h}, style)`、`c:draw_line(x0, y0, x1, y1, style)`
  - `c:draw_path(path_ud_or_svg_d_str, style)`
  - `c:draw_text(utf8_str, x, y, style)`（内部走同一套 `yacut::text::layout_text()` 缓存 -> `draw_glyph_run` `SkTextBlob`！）
  - `c:draw_svg(svg_scene_or_xml_str [, {x, y, w, h}])`、`c:draw_scene(cached_scene [, x, y])`
  - `c:with_transform({ x = 0, y = 0, scale = 1, scale_x = ..., scale_y = ..., rotate = 0, skew_x = 0, skew_y = 0, anchor = {ax, ay} }, fn)`（自动 `save()` -> 变换 -> `pcall/call fn()` -> 确保 `restore()` 平衡！）
  - `c:with_clip(rect_or_path, fn [, opts])`（支持 `{x, y, w, h}`、`{x, y, w, h, rx = ...}` 或 `path_ud`）
  - `c:with_layer({ opacity = 1.0, blend = "source_over", blur = 0.0 }, fn)`
- **样式表双命名兼容（W3C 标准 SVG 属性名 + AI 简写别名 100% 互通）**：
  - 同时绘制填充与描边：当 `style` 同时提供 `fill`（或 `fill_shader`）与 `stroke`（或 `stroke_shader`）时，先画一遍 Fill Pass，再画一遍 Stroke Pass（与 SVG 标准绘制序一致！）；若仅提供 `shader`：存在 `stroke_width` 且无 `fill` 时作用于描边，否则作用于填充；
  - 兼容键名：`fill`、`stroke`、`stroke_width`（别名 `width`）、`stroke_linecap`（别名 `cap`: `"butt"|"round"|"square"`）、`stroke_linejoin`（别名 `join`: `"miter"|"round"|"bevel"`）、`stroke_miterlimit`、`stroke_dasharray`（别名 `dash`: `{on, off, ...}`）、`stroke_dashoffset`（别名 `dash_offset`）、`opacity`、`fill_opacity`、`stroke_opacity`、`trim = {start, end [, offset]}`（或 `{start = ..., end = ..., offset = ...}`）、`shader`、`fill_shader`、`stroke_shader`、`shadow = {dx, dy, blur, color}`、`blur`、`blend`（`"normal"|"source_over"|"add"|"multiply"|"screen"|"overlay"|"soft_light"`）；
  - 颜色解析：支持 `"#RGB"`、`"#RGBA"`、`"#RRGGBB"`、`"#RRGGBBAA"`（sRGB 字符串：在 `working_color_is_linear` 下自动 `srgb_to_linear` 转为线性浮点）以及 `{r, g, b [, a]}` 浮点表（默认按线性工作空间直通，**保留 `> 1.0` 超白 HDR 能量不截断**！）。

#### 模块 3：`anim.*`（100% 纯函数确定性动效数学，对标 `fframes` & `Remotion`）
- `anim.spring(t_sec [, opts])` / `anim.spring(opts)`：
  - 参数 `{ mass = 1.0, stiffness = 180.0, damping = 20.0, velocity = 0.0, from = 0.0, to = 1.0, overshoot_clamping = false }`；
  - 精确闭式解阻尼谐振子（覆盖欠阻尼 $\zeta < 1$、临界阻尼 $\zeta = 1$、过阻尼 $\zeta > 1$；$t \le 0$ 返回 `from`），**零跨帧积分状态，任意时刻随机 Seek 精度达 $10^{-12}$**；
  - **双态调用**：传 `(t_sec, opts)` 直接返回数值；仅传 1 个 table 参数 `anim.spring{ mass = 1, stiffness = 200, damping = 18 }` 时返回一个纯函数闭包 `function(u)`，可直接传给 `anim.timeline` 或 `anim.interpolate` 的 `easing` 字段（与 `docs/fframes_and_skia_vector_research.md` §6.2 样板代码逐字兼容！）——注意当 `anim.spring{...}` 作为 `timeline` 段的 `easing` 时，传入段内真实经过秒数 $(t - t_0)$（或归一化时长），使物理刚度具有真实时间物理量纲！
- `anim.timeline(t, segments [, default_val])`：
  - `segments` 为数组 `{ { at = {t0, t1}, from = v0, to = v1, easing = "ease_out_cubic" | fn }, ... }`；
  - $t < \text{seg}[1].t_0$ 返回首段 `from`（或 `default_val`）；落在某段 $[t_0, t_1]$ 内按该段插值；落在两段空隙之间自动保持上一段末尾 `to` 值（Hold）；超过末段 $t_1$ 保持末段 `to` 值；
- `anim.interpolate(t, in_range, out_range [, opts])`：
  - 100% 对标 `Remotion`：支持多段单调数组 `in_range = {0, 0.5, 1.0}`, `out_range = {0, 100, 20}`；
  - `opts`：`{ easing = ..., extrapolate = "clamp" | "extend" | "identity", extrapolate_left = ..., extrapolate_right = ... }`（默认 `"clamp"`）；
- `anim.stagger(index_1_based, total_count, global_progress [, overlap])`：计算多元素错峰局部进度 $\in [0, 1]$（`overlap` 默认 `0.5`）；
- `anim.bezier(x1, y1, x2, y2)`：返回调用 `core::eval_cubic_bezier_1d` 的缓动函数（亦可传 `anim.bezier(x1, y1, x2, y2, u)` 5 参数直接求值）；
- 内置命名缓动函数与字符串名全对齐：`linear`, `hold`, `ease_in`, `ease_out`, `ease_in_out`, `ease_in_quad`, `ease_out_quad`, `ease_in_out_quad`, `ease_in_cubic`, `ease_out_cubic`, `ease_in_out_cubic`, `ease_in_quart`, `ease_out_quart`, `ease_in_out_quart`, `ease_in_quint`, `ease_out_quint`, `ease_in_out_quint`, `ease_in_expo`, `ease_out_expo`, `ease_in_out_expo`, `ease_in_back`, `ease_out_back`, `ease_in_out_back`；
- 确定性伪随机与梯度噪声（替代被沙箱禁用的 `math.random`）：
  - `anim.hash(i [, seed]) -> [0.0, 1.0)`（基于 SplitMix64 确定性哈希）；
  - `anim.noise2d(x, y [, seed]) -> [-1.0, 1.0]`（确定性 2D Simplex/Perlin 连续梯度噪声）。

#### 模块 4：`text.*`（复用 `yacut::text::layout_text`，与 `c:draw_text` 100% 零像素偏差）
- 样式表参数 `{ font_family = "", font_asset = "", font_size = 32, font_weight = 400, italic = false, line_height = 1.2, letter_spacing = 0.0, align = "left"|"center"|"right", max_lines = 0, language = "en" }`（注意：`text.*` 默认 `align = "left"`, `wrap_mode = no_wrap` 用于 `measure`，`auto_wrap` 用于 `break_lines`）；
- `text.measure(utf8_str, style) -> tbl`：
  - 返回 `{ width, height, line_count, ascent, descent, baseline_y, baseline_centered }`（其中 `baseline_centered` 为在高度 `box_h = height + pad_y*2` 中垂直居中时的基线相对中心偏移 `(ascent - descent) * 0.5`，使 `docs/fframes_and_skia_vector_research.md` §6.2 胶囊文字垂直居中一行写通！）；
- `text.break_lines(utf8_str, max_width_px, style) -> tbl`：
  - 返回 `{ width, height, line_count, lines = { { text = "...", x = ..., y = ..., baseline_y = ..., width = ..., height = ..., ascent = ..., descent = ... }, ... } }`（每行 `text` 由 `codepoints[cp_start..cp_end)` 精确编码回 UTF-8）；
- **排版缓存共享**：`Impl` 内部维护有界 LRU `CachedTextLayout` 表（上限 128 条），`text.measure(...)` 与紧接着的 `c:draw_text(...)` 命中同一份 `CachedTextLayout`，将完全相同的 `(FontFaceHandle, glyph_id, x, y)` 序列按 `FontFaceHandle` 分批送入 `VectorSceneBuilder::draw_glyph_run()`（注意：`c:draw_text(str, x, y, style)` 中 `y` 默认为首行基线 Y 坐标，若传 `style.origin = "top_left"` 则按文本框左上角 `(x, y)` 绘制，默认基线语义与 SVG `<text x y>` 及 HTML5 Canvas `fillText` 100% 一致！）。

---

## 4. 分步执行与验收清单

1. **Step 1（无环 CMake 拓扑重排）**：调整 `src/yacut/CMakeLists.txt` 子目录顺序并在 `src/yacut/effect/CMakeLists.txt` 链接 `PRIVATE yacut_vector yacut_text`，编译验证零警告、零链接环；
2. **Step 2（`src/yacut/vector/` 几何、程序化画笔、`SkTextBlob` 与 SVG 覆写）**：实现 `vector_path`、`vector_shader`（SkSL SHA-256 编译缓存 + Perlin Noise + HDR Gradients）、`vector_text`、`vector_scene` 扩展与 `apply_svg_style_overrides`，确保 `src/yacut/vector/*.hpp` 零 `<Sk*.h>` 泄漏；
3. **Step 3（`src/yacut/effect/` 多输出端口、JSON 只读代理表与 `CanvasPass` 契约）**：完成 `EffectManifest` / `InlineEffectSpec`（`outputs[]`、`view_box`、`svgs`、`"type": "json"`、可选省略 `entry_shader`）与 `PassDispatch` / `EffectEvalPlan::exports`；
4. **Step 4（落地四大 Lua DSL 模块）**：实现 `anim.*`、`svg.*`、`canvas.*`、`text.*` + `json.decode` 与分级沙箱配额；
5. **Step 5（完备单测与 GPU 对账 `tests/unit/lua_vector_dsl_test.cpp`）**：
   - 验证 `VectorPath::pos_tan` 在直线/三次贝塞尔/多子轮廓上的坐标与切线角度精度、`trim`（含跨越起点的 `offset` 回绕）与 `dash` 组合光栅化；
   - 验证 **三大内置程序化画笔**：`canvas.shader`（SkSL 编译缓存命中、自动反射 `float`/`vec4`/`layout(color)`、嵌套 `canvas.noise` 子画笔、语法错误安全返回诊断）、`canvas.noise`（fractal vs turbulence 非空像素分布）、Linear/Radial/Sweep 渐变在 `RGBA16F`（CPU raster 与当前平台 GPU `IVectorRenderer`）下保留 `> 1.0` 超白 HDR 浮点值不截断；
   - 验证 `docs/fframes_and_skia_vector_research.md` §6.2 中的 **模式 A（`svg.render` + `anim.timeline` + `anim.spring` + `text.break_lines`）** 与 **模式 B（`canvas.render` + `path:pos_tan` + `text.measure` + `c:draw_text`）** 两段样板脚本一字不改直接跑通求值与 GPU/CPU 渲染；
   - 验证 `"type": "json"` 结构化图表参数在 Lua 内的 `#p.series`、`ipairs(p.series)`、`pairs(p.config)` 正常遍历，且尝试写入 `p.series[1] = 0` 被只读代理拦截报错；
   - 验证多 Pass `VectorPass (rt_card) -> ShaderPass (final)` 与多输出端口 `outputs = {"final", "mask"}` + `exports = { final = "input_a", mask = "rt_mask" }` 求值计划及非法越界拦截（如 `generator` 引用 `"input_a"`、读未写 `"rt_*"`、`VectorPass` 传 `inputs`）；
   - 全量跑通 `ctest --output-on-failure`（特别是既有 `lua_effect_evaluator_test`、`shader_compiler_test`、`skia_vector_renderer_test` 100% 零回归），在独立分支提交清晰 Commit。
