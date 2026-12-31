# YACut 草稿规范实现计划与进展

> **更新日期**：2026-12-19  
> **关联设计文档**：[draft_v1_design.md](draft_v1_design.md)  
> **格式策略决议**：本项目处于开发期未正式发布，**不再维护多版本草稿兼容**，直接统一采用 **三段式 JSON**（L3 `canvas`/`assets{}` + L2 `tracks[]` + L1 顶层 `params{}`），废弃早期内联 `assets[]` 数组、`attachments[]` 与轨道/片段内联音频参数写法。

---

## 1. 什么是三段式 JSON？

将草稿按运行时代价物理隔离为三个顶层区块：

```json
{
  "canvas": { "width": 1280, "height": 720 },
  "assets": {
    "a1": { "path": "media/a.mp4" },
    "a2": "media/b.mp4"
  },
  "tracks": [
    {
      "id": "v1",
      "kind": "video",
      "clips": [
        {
          "id": "c1",
          "type": "video",
          "asset": "a1",
          "layer": 0,
          "timeline": { "start": 0, "end": 3000 },
          "source": { "in": 0 }
        }
      ]
    }
  ],
  "params": {
    "tracks": { "v1": { "volume": 0.8 } },
    "clips": {
      "c1": { "x": 0.25, "y": -0.1, "scale": 0.5, "volume": 0.5, "fade_in": 200 }
    }
  }
}
```

- **L3 重资源层（`canvas` + `assets{}`）**：变更触发打开/关闭文件或重建画布；
- **L2 拓扑骨架层（`tracks[]`）**：仅描述时间线结构与源映射，变更触发 `Timeline`/`RenderPlan` 重编译并按 ID 复用热解码会话；
- **L1 热更参数层（`params{}`）**：仅描述可变参数，变更走 `EffectParamsVersion` 原子快照热更，支持播放中无感生效。

---

## 2. 逐项实现度矩阵（5 阶段追踪）

> 阶段定义：**① JSON 解析/序列化** → **② `DraftDocument` 内存模型** → **③ 编译与 `YACutEditor` 绑定** → **④ Wired 到 `RenderPlan`** → **⑤ 真实算子/管线执行**  
> 图例：`✅` 已实现 ｜ `🟡` 部分实现 / 占位 ｜ `❌` 未实现

### 2.1 顶层结构与增量热更

| 规范项 | ① JSON | ② Model | ③ Editor | ④ Plan | ⑤ 执行 | 说明与待办 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **三段式顶层 JSON**（`canvas` / `assets{}` / `tracks[]` / `params{}`） | ✅ | ✅ | ✅ | ✅ | ✅ | 统一三段式解析与紧凑序列化（`parse_draft` / `serialize_draft`） |
| **L3 / L2 / L1 自动降级与防假 Diff** | ✅ | ✅ | ✅ | ✅ | ✅ | `diff_draft_level` + 默认值 canonical 归一化 + `assets` Map + `clips` 排序；`Exporter` 非运行态自动 `detach→attach` |
| **L1 热更入口 `update_params`**（C++ API + JSON Patch） | ✅ | ✅ | ✅ | ✅ | ✅ | 支持 `update_params(DraftParams / lambda / params_patch_json)`，视频+音频均支持播放态无感热更、暂停态自动刷静帧 |
| **图层包围盒与画布点击拾取**（`query_clip_bounds` / `hit_test` / `query_layer_bounds`） | — | — | ✅ | — | ✅ | 独立实现于 `editor_bounds.cpp` + `core/layer_geometry.{hpp,cpp}`，与 `CompositorOp` 共享 `fit_transform_matrix`、双快照全线程安全 |
| **稳定整数 ID 映射（`DraftIdRegistry`）** | — | — | ✅ | ✅ | ✅ | `AssetId` / `TrackId` / `ClipId` / `EffectId`（`intern_effect` / `find_effect`）全量落地 |
| **资源包 / 字体资产（`.yafx` / `.ttf`）** | ✅ | ✅ | ✅ | ✅ | ✅ | `.yafx` Phase 1–5 全链路闭环（`src/yacut/effect/` 加载器/SPIR-V 门禁/SHA-256 注册表/`DirectUniformEvaluator` + `third_party/lua54` Lua 5.4.7 纯函数沙箱 `LuaEffectParamEvaluator` + `tools/pack_yafx.py` 多着色器打包 + `burn_wipe.yafx`/`burn_wipe_lua.yafx`/`glow_burn_wipe.yafx`/`retro_prism.yafx` + Metal/Vulkan `ICustomShaderRenderer` + `EffectGpuCache` + 草稿 `track.transitions[]` / `clip.effects[]` / `params.effects[id]` + `YACutEditor::register_effect_package` + Phase 5 Multi-Pass 声明式 GPU 编排 `shaders{}` / `"rt_*"` 乒乓 / `builtin:*` 短路）；字体 `.ttf` 仍待阶段 E |
| **素材级 IDT `.cube` 与色彩覆盖（`assets[id].idt` / `color_override`）** | ✅ | ✅ | ✅ | ✅ | ✅ | L3 素材级语义声明（`idt`: `lut`/`output_transfer`/`output_primaries`；`color_override`: `primaries`/`transfer`/`matrix`/`range`），加载期自动线性烘焙，`OpContext` 缓存注入 GPU/CPU `ColorNormalizeOp`，`YACutEditor::dump_plan()` 可视化输出 |

### 2.2 L2 拓扑骨架（`tracks` / `clips` / `effects` / `transitions`）

| 规范项 | ① JSON | ② Model | ③ Editor | ④ Plan | ⑤ 执行 | 说明与待办 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **`video` / `audio` 轨与 `video` / `image` / `audio` 片段** | ✅ | ✅ | ✅ | ✅ | ✅ | 全链路闭环（含 Lottie / SVG / 动图 / 10-bit HDR / Alpha） |
| **方案 B 时间与越界语义**（无 `source.out`、`speed`、`reversed`、EOS 透明/静音） | ✅ | ✅ | ✅ | ✅ | ✅ | 全链路闭环 |
| **同轨交叠默认 `cross_dissolve` 转场** | ✅ | ✅ | ✅ | ✅ | ✅ | `Timeline::query` → `TransitionOp` → GPU 双层 `dissolve` 全通 |
| **显式 `track.transitions[]`**（`handle`/`ripple` + `overflow` + `.yafx` 资源包转场） | ✅ | ✅ | ✅ | ✅ | ✅ | 声明式 `duration + alignment` 展开、防 3 路交叠、伴随音频交叉淡化、逻辑/路径型单 Pass 与 Phase 5 多 Pass `.yafx`（`shaders{}` / `"rt_*"` 乒乓 / `builtin:*` 短路）绑定及 GPU `ICustomShaderRenderer` 执行全通 |
| **默认叠放顺序**（`tracks[]` 下标继承默认 `layer`） | ✅ | ✅ | ✅ | ✅ | ✅ | 省略 `layer` 时自动继承视频轨道在 `tracks[]` 中的下标 |
| **音画分离开关 `clip.has_audio`** | ✅ | ✅ | ✅ | — | ✅ | 置 `false` 时视频片段不进入 `audio_timeline()` |
| **视觉算子链 `clip.effects[]`**（`.yafx` 滤镜链 / `mask_from` / `track_matte`） | ✅ | ✅ | ✅ | ✅ | ✅ | `.yafx` 单/多 Pass 片段滤镜链与 `EffectOp`（与 `TransitionOp` 共用 `execute_yafx_package`、`params.effects[id]` L1 关键帧与 `bypass` 热更、`retro_prism.yafx` + Draft 20）已全链路闭环；`mask_from` / `track_matte` 与 `MaskApplyOp` 仍待接入 |
| **音频变速不变调 `clip.preserve_pitch`** | ✅ | ✅ | ✅ | — | ✅ | 默认 `true`；`speed != 1.0` 时启用多声道流式 Signalsmith Stretch 保音高变速（`0.1x–8.0x`，`> 8.0x` 自动静音，正放/倒放、实时/离线导出全通） |
| **调节层 `type: "adjustment"`** | ❌ | ❌ | ❌ | ✅ | 🟡 | `RenderPlan` 已有 `TrackModifierSpec::is_adjustment_layer`，`eval_effect()`（`src/yacut/editor/ops/effect_op.cpp`）已真实执行 `.yafx` 资源包；草稿 `adjustment` 片段尚未接入，仅 `eval_mask_apply()` 仍为透传占位 |
| **文字/字幕轨 `type: "text"`**（静态标题 / `cues[]` / `.srt`·`.ass`） | ❌ | ❌ | ❌ | ❌ | ❌ | 全链路未实现 |
| **音频算子链 `clip.audio_effects[]`** | ❌ | ❌ | ❌ | ❌ | 🟡 | `hal::IAudioEffect` 接口已定义，未接入草稿与 `AudioPipeline` |
| **曲线变速 `speed_curve`** | ❌ | ❌ | ❌ | ❌ | ❌ | 全链路未实现 |

### 2.3 L1 参数表（`params`）与关键帧

| 规范项 | ① JSON | ② Model | ③ Editor | ④ Plan | ⑤ 执行 | 说明与待办 |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **平移与缩放**（`x`, `y`, `scale`, `scale_x`, `scale_y`） | ✅ | ✅ | ✅ | ✅ | ✅ | 全链路闭环（含播放态 L1 热更 + 暂停态静帧刷新） |
| **旋转、锚点、不透明度**（`rotation`, `anchor_x/y`, `opacity`） | ✅ | ✅ | ✅ | ✅ | ✅ | 全链路闭环（含关键帧、`fit_transform_matrix` 与包围盒 OBB 同源、CPU/Metal/Vulkan 合成器全通） |
| **水平/垂直镜像翻转**（`flip_x`, `flip_y`） | ✅ | ✅ | ✅ | ✅ | ✅ | 围绕锚点的原位镜像翻转，与正向 `scale`/`rotation` 正交，L1 播放态无感热更 |
| **图层混合模式**（`blend_mode`） | ✅ | ✅ | ✅ | ✅ | ✅ | 全 6 种模式（`normal`/`source_over`、`add`、`multiply`、`screen`、`overlay`、`soft_light`），CPU/Metal/Vulkan 全通且支持 L1 热更 |
| **四边归一化裁剪**（`crop_left/top/right/bottom`） | ✅ | ✅ | ✅ | ✅ | ✅ | 全链路闭环（含关键帧、CPU/Metal/Vulkan UV 裁切不拉伸、全裁空自动跳过） |
| **音频参数**（`volume`, `mute`, `fade_in`, `fade_out`） | ✅ | ✅ | ✅ | — | ✅ | 已迁入 `EffectParamsVersion`；支持播放态 L1 热更、`volume` 关键帧 64-sample Sub-block 求值与 ~5ms Linear Gain Ramping 防爆音（`mute` 保持静态开关） |
| **特效/转场参数**（`params.effects[id]`：`bypass` + 动态 `args`） | ✅ | ✅ | ✅ | ✅ | ✅ | 支持全部 9 种 `AnimValueType` 静态值/关键帧与 RFC 7396 Patch，播放态 `EffectParamsVersion` 零 rebuild 热更，暂停态自动刷静帧 |
| **关键帧动画 `AnimTrack<T>`**（泛型曲线 + 类型特化插值器） | ✅ | ✅ | ✅ | ✅ | ✅ | 核心 `core::AnimTrack<T>` 与视频（变换/旋转/锚点/透明度/裁剪）+ 音频（`volume` Sub-block 爬坡）全通 |

---

## 3. 后续推进顺序与当前阶段状态

1. **阶段 A（✅ 已完成）**：统一三段式 JSON 解析/序列化 + `update_params(params_patch_json)` + 全量测试草稿迁移；
2. **阶段 C（✅ 核心已完成）**：泛型 `AnimTrack<T>` + `ValueInterpolator<T>`（覆盖 `double`/`int64`/`BigNumber`/`Vec2·3·4`/`ColorRGBA`/`bool`/`string`，显式 `AnimValueType`、比例缓动 + Value Graph 相对手柄 + `Vec2/3` 空间路径）已落地并接通视频变换关键帧；
3. **阶段 B（✅ 已完成）**：打通 `rotation` / `anchor_x·y` / `opacity` + `crop_left/top/right/bottom`（CPU/Metal/Vulkan）+ 音频参数迁入 `EffectParamsVersion`（含 Sub-block 音量关键帧与 ~5ms Gain Ramping）+ `clip.has_audio` + 默认 `tracks[]` 下标叠放顺序；
4. **阶段 D（🟡 进行中 · `.yafx` 特效/转场/调节层）**：`.yafx` **Phase 1–5 转场全链路及单片段 `clip.effects[]` + `EffectOp` 均已完成并合入 `master`**——涵盖资源包加载/SPIR-V 门禁/`tools/pack_yafx.py`、HAL `ICustomShaderRenderer` + `hal/custom_shader_common.hpp` + Metal/Vulkan 后端（含程序句柄引用计数）、`BoundedLruCache` / `EffectGpuCache`、Lua 5.4.7 纯函数沙箱、Phase 5 Multi-Pass `"rt_*"` 乒乓与 `builtin:*` 短路、`track.transitions[]` 与 `clip.effects[]`（复用 `execute_yafx_package`）、`params.effects[id]` L1 关键帧与 `bypass` 热更，附 `burn_wipe.yafx` / `burn_wipe_lua.yafx` / `glow_burn_wipe.yafx` / `retro_prism.yafx` 与 Draft 17–20 跨 macOS Metal / Windows Vulkan 实测闭环；阶段 D 剩余项为 `adjustment` 调节层、`MaskApplyOp` 跨轨遮罩与 `clip.audio_effects[]`；
5. **阶段 E（待做 · 文字与字幕）**：落地 `text` 轨、字体资产加载、`cues[]` / `.srt`·`.ass` 字幕解析与排版光栅化；
6. **阶段 F（待做 · 曲线变速）**：`speed_curve` L2 编译期积分 LUT + 视频/音频变比率执行（含可选保调 WSOLA）。

---

## 4. 关键帧系统架构方案（表达、运算与运行时处理）

本节定义阶段 B/C 共用的关键帧技术方案。核心设计原则是将**时间与缓动（统一）**、**值空间插值（按类型特化）**以及**显式类型系统（面向动态 Shader/Effect 绑定）**正交解耦。

### 4.1 表达层：显式 `AnimValueType` + 泛型 `core::AnimTrack<T>`

将关键帧模板置于 `src/yacut/core/`（而非 `draft/`），使 `DraftDocument`（`DraftParams`）、运行时 `EffectParams` 与后续动态 Shader 绑定共用同一套强类型值模型：

```cpp
namespace yacut::core {

// 1) 显式值类型枚举（与 AnimValue 一一对应，供动态 Shader/Effect 反射绑定与零 IO 解析保真）
enum class AnimValueType : std::uint8_t {
  f64,          // 对应 Shader float/double
  i64,          // 对应 Shader int/uint
  big_number,   // 高精度大数（十进制/定点数）
  boolean,
  vec2,
  vec3,
  vec4,
  color_rgba,   // 显式区分于 vec4，携带色彩空间插值语义
  string,
};

// 2) 通用时间/缓动层：与值类型 T 无关
enum class EasingKind : std::uint8_t {
  linear,
  hold,
  ease_in,
  ease_out,
  ease_in_out,
  bezier,       // 归一化比例缓动 [x1, y1, x2, y2]
  handles,      // Value Graph 相对手柄 (dt, dv)
};

double eval_easing(EasingKind kind, const std::array<float, 4>& ease, double raw_u) noexcept;

// 3) 基础值类型
struct Vec2 { double x = 0.0; double y = 0.0; bool operator==(const Vec2&) const noexcept = default; };
struct Vec3 { double x = 0.0; double y = 0.0; double z = 0.0; bool operator==(const Vec3&) const noexcept = default; };
struct Vec4 { double x = 0.0; double y = 0.0; double z = 0.0; double w = 0.0; bool operator==(const Vec4&) const noexcept = default; };
struct ColorRGBA { float r = 1.0F; float g = 1.0F; float b = 1.0F; float a = 1.0F; bool operator==(const ColorRGBA&) const noexcept = default; };
struct BigNumber { /* 高精度十进制/定点数表示，不经 double 降精度 */ };

// 4) 类型特化插值器接口
template <typename T>
struct ValueInterpolator {
  static T lerp(const T& a, const T& b, double u, std::uint8_t mode = 0);
};

// 5) 泛型关键帧与轨道（强类型、静态态零堆分配）
template <typename T>
struct AnimKeyframe {
  double t = 0.0;                           // 域内时间（clip/track: ms；transition: [0, 1]）
  T value{};
  EasingKind easing = EasingKind::linear;
  std::array<float, 4> ease{0, 0, 1, 1};    // bezier 比例缓动：[x1, y1, x2, y2]
  // Value Graph 相对控制柄（handles 模式，仅标量/数值通道使用）
  double in_dt = 0.0, in_dv = 0.0;
  double out_dt = 0.0, out_dv = 0.0;
  // Spatial Path 空间切线（仅 Vec2/Vec3 使用，可通过 trait / if constexpr 零开销裁剪）
  std::uint8_t mode = 0;                    // 类型专属插值策略（如颜色空间、字符串步进模式）

  bool operator==(const AnimKeyframe&) const noexcept = default;
};

template <typename T, typename Interpolator = ValueInterpolator<T>>
struct AnimTrack {
  T constant{};
  std::vector<AnimKeyframe<T>> keyframes;   // 空 = 静态常值（零堆分配）

  bool is_constant() const noexcept { return keyframes.empty(); }
  T eval(double t) const;
  void normalize();                         // 排序、同 t 去重、clamp 贝塞尔时间坐标保证单调

  bool operator==(const AnimTrack&) const noexcept = default;
};

// 开放算子参数（params.effects[id].args）统一承载和类型
using AnimValue = std::variant<
    AnimTrack<double>,
    AnimTrack<std::int64_t>,
    AnimTrack<BigNumber>,
    AnimTrack<bool>,
    AnimTrack<Vec2>,
    AnimTrack<Vec3>,
    AnimTrack<Vec4>,
    AnimTrack<ColorRGBA>,
    AnimTrack<std::string>>;

}  // namespace yacut::core
```

**JSON 显式类型与 Shader 动态绑定规则**：
- **内建已知字段**（`params.clips[id]` 的 `x`/`opacity`/`color`/`text` 等）：Schema 静态已知，JSON **无需写 `"type"`**，解析直接落入强类型 `AnimTrack<T>`。
- **动态算子参数 `params.effects[id].args`**：支持显式 `"type"` 标签（`"f64"` / `"i64"` / `"bignumber"` / `"bool"` / `"vec2"` / `"vec3"` / `"vec4"` / `"rgba"` / `"string"`），用于消歧 `i64` vs `f64`、`rgba` vs `vec4`、`bignumber` vs `string`：
  - 写了 `"type"`：`parse_draft()` 在**无文件 IO** 下直接构造精确 `AnimTrack<T>`；
  - 省略 `"type"` 的裸字面量按默认推断（number → `f64`，bool → `boolean`，string → `string`，len 2/3/4 → `vec2`/`vec3`/`vec4`）；
  - `serialize_draft()` 对 `args` 中的易歧义类型（`i64`、`bignumber`、`color_rgba`）始终显式写出 `"type"`，保证往返无损。
- **Shader / Effect 反射绑定（`ParamSchema`）**：Effect/Shader 加载时声明 `ParamSchema`（`name`, `AnimValueType`, `default_value`, `uniform_offset / binding_slot`）：
  - 绑定期校验类型匹配（允许少量安全提升如裸 `vec4 → color_rgba`，不匹配则报 warning 回退默认值，绝不破坏 GPU Uniform Buffer）；
  - 每帧求值产出强类型 `EvaluatedValue`，执行期按预计算 `uniform_offset` 直接拷贝进 Metal/Vulkan Uniform Buffer，热路径零字符串查找。

**规范化与语法糖规则**：
- **静态零开销**：`keyframes.empty()` 时不产生任何堆分配，`is_constant()` 为 `true` 时直接返回 `constant`。
- **Canonical 防假 Diff**：`normalize()` 按 `t` 升序、同 `t` 保留最后一条、`keyframes.size() == 1` 折叠为 `constant`；但 ≥ 2 个关键帧值全相等时**不自动折叠**，保留用户多点编辑意图。
- **`scale` 语法糖展开**：解析 JSON 时统一展开为独立的 `scale_x` / `scale_y`；序列化时若 `scale_x == scale_y` 合并回 `scale`。
- **时间域基准**：Clip 及 `clip.effects[]` 为相对 `clip.timeline_start` 的局部毫秒；Track 级为全局时间线毫秒；Transition 为归一化进度 `[0.0, 1.0]`。

### 4.2 曲线关键帧表达与运算层

#### 三合一曲线模型（底层统一为 4 点三次贝塞尔）
1. **比例缓动模式（`ease_in` / `ease_out` / `ease_in_out` / `bezier`）**：给预设与 Agent 使用，拖拽 $t$ 或修改 $v$ 时形状自动按比例缩放。求值时映射为 4 点：$P_1 = (t_0 + x_1\Delta t,\; v_0 + y_1\Delta v)$，$P_2 = (t_0 + x_2\Delta t,\; v_0 + y_2\Delta v)$。
2. **Value Graph 相对手柄模式（`handles`：`out_handle: [dt, dv]` / `in_handle: [dt, dv]`）**：给专业曲线编辑器使用，相邻两帧拼出 $P_1 = (t_0 + k_0.\text{out\_dt},\; v_0 + k_0.\text{out\_dv})$，$P_2 = (t_1 + k_1.\text{in\_dt},\; v_1 + k_1.\text{in\_dv})$：
   - 拖动关键帧时相对手柄自动跟随；
   - 支持 $v_0 = v_1$ 时的拱形/回弹曲线（$dv \neq 0$）；
   - 支持多帧 C1 连续平滑（左右手柄共线反向）与独立折角；
   - 约束 $P_{1,t}, P_{2,t} \in [t_0, t_1]$ 保证 $t(s)$ 严格单调递增，与比例缓动共用同一 **Newton-Raphson（4–6 次，容差 $10^{-6}$）+ 导数趋零回退二分（8–10 次）** 求解器（~20–40ns/次）。
3. **空间运动路径（Spatial Path，针对 `Vec2` / `Vec3`）**：路径与速度解耦：
   - `in_spatial` / `out_spatial`（相对 `Vec2`/`Vec3` 切线）定义几何三次贝塞尔弧线 $B(s)$；
   - 时间 `easing` 算出归一化进度 $u(t) \in [0, 1]$；
   - `normalize()` 时对每段空间曲线采样 16–32 点预建**弧长查找表（Arc-Length LUT）**，将 $u$ 映射为弧长等距参数 $s(u)$，保证 `linear` 缓动下沿弧线真正匀速运动。

#### 各类型 `ValueInterpolator<T>` 特化策略

| 值类型 `T` | 插值策略与 `mode` | 典型用途 |
| :--- | :--- | :--- |
| **`double` / `float`** | 连续线性/贝塞尔插值（允许过冲） | `x`/`y`/`scale`/`rotation`/`opacity`/`volume` |
| **`std::int64_t`** | `llround(a + (b - a) * u)` 量化取整，或 `hold` 离散跳变 | 计数 HUD、帧号、离散档位、随机种子 |
| **`BigNumber`** | 大数域内按定点数/有理数比例 $u$ 高精度插值并舍入，不经 `double` 降精度 | 金融/大额数字滚动、超长整型计数器 |
| **`Vec2` / `Vec3` / `Vec4`** | 分量同步插值；`Vec2`/`Vec3` 支持 Spatial Path + 弧长 LUT | 2D/3D 运动轨迹、锚点、阴影偏移、Shader 向量 uniform |
| **`ColorRGBA`** | 整体颜色插值，按 `mode` 选色彩空间：`linear_rgba`（默认）、`oklab`（感知均匀）、`hsv`（色相旋转）、`srgb` | 文字/描边/底框颜色、纯色层、调色 Tint |
| **`bool`** | `hold`（或阈值切换 `u >= 1.0 ? b : a`） | `bypass`、`mute`、可见性开关 |
| **`std::string`** | 将 $\text{clamp}(u, 0, 1)$ 映射到可数顺序步数 $k = \text{round}(u \cdot D(s_0, s_1))$：`hold`（阶跃切换）、`prefix`（UTF-8 打字机）、`edit`（最短编辑距离步进）、`lex`（字符表顺序滚动） | 标题打字机、字幕切换、翻牌字符动画、枚举参数 |

- **画布坐标预换算**：`DraftParams → EffectParams` 编译时，将归一化平移曲线各关键帧值乘以 `canvas_width` / `canvas_height`；画布变更属于 L3 必触发重编，运行期求值直接产出像素值。

### 4.3 运行时处理：视频与音频分流

核心原则：**`EffectParams` 存曲线（`AnimTrack<T>`），`RenderPlan` 存当帧求值后的静态定值 `T`**。

#### 视频管线（帧级求值）
- `EffectParams` 升级为保存视频/音频/特效的 `AnimTrack<T>` 曲线表，通过 `EffectParamsVersion::publish()` / `acquire()` 做线程安全不可变快照替换。
- `build_render_plan(spec, pts, effect_params)` 在构建本帧节点时，按各节点的局部时间调用 `eval()`，将结果固化为纯值写入 `CompositorLayerDesc`、`EffectOp`、`TransitionOp`。
- **收益**：下游所有算子与 GPU/CPU 渲染器无感知关键帧；播放、Scrub、倒放、变速、导出、Grabber 100% 一致；播放态修改曲线仅走 L1 快照发布，零 rebuild。
- **拓扑缓存约束**：若未来启用 `RenderPlan` 的 `[valid_start, valid_end)` 拓扑复用，原地刷新帧参数时必须同步重算含动画曲线的字段。

#### 音频管线（Sub-block 求值 + Gain Ramping）
- 将音频参数（`track.volume` / `track.mute` / `clip.volume` / `clip.mute` / `fade_in` / `fade_out`）从 `Timeline::Clip` 迁入 `EffectParamsVersion`，使音频支持播放态 L1 热更。
- 静态无跳变时走原常数增益快速路径；存在关键帧或检测到相邻 Block 增益跳变时，按 **64–128 samples（≈ 1.3–2.7ms）子块**求值目标增益并在子块内逐样本线性插值（Linear Gain Ramping，5–10ms 过渡），消除阶梯声与热更爆音。

### 4.4 曲线变速（`speed_curve`）实现与 L2 边界

`speed_curve` 可直接**复用**标量 `AnimTrack<double>`（带 `ease` / `handles`）作为草稿输入曲线（纵轴为瞬时倍率 $v(\tau) \ge 0$），但运行时归属 **L2 拓扑层**而非 L1：
- **时间映射本质是积分**：源素材消耗量 $\Delta s(t) = \int_0^t v(\tau)\,d\tau$（倒放时 `source_ts = source_in - Δs(t)`，正放时 `source_in + Δs(t)`）；
- **L2 编译期预建单调分段积分 LUT**：在 `compile_draft()` / `Timeline` 构建时，用自适应 Simpson / 高斯求积对曲线按步长（如每 10–20ms）积分生成单调递增表 `(timeline_t_i, source_offset_i, inst_speed_i)`，运行期 `O(log N)` 二分 + 局部线性/二次插值直接给出精确 `source_ts` 与瞬时倍率，零运行期积分开销；
- **视频与音频执行**：视频按 `source_ts` 逐帧解码（`ClipDecodeOp` 已带 `source_ts`，天然兼容）；音频按每个 20ms Block 查表得到该块的源区间 `[src_start, src_end)` 与瞬时倍率，喂给变比率重采样器 / WSOLA（保调变速）平滑过渡。
