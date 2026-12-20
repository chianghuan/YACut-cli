// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 泛型关键帧动画系统（零 JSON / FFmpeg / OS SDK 依赖）：
//
// 核心设计：
// 1. 时间与缓动层（统一）：EasingKind / eval_easing / 4 点三次贝塞尔求解器，与值类型 T 无关；
// 2. 值空间插值层（按类型特化）：ValueInterpolator<T> 支持 double / float / int64 / BigNumber /
//    bool / Vec2·3·4（含 Vec2/Vec3 Spatial Path 弧长参数化）/ ColorRGBA（linear_rgba / oklab /
//    hsv / srgb）/ std::string（hold / UTF-8 prefix / edit 距离步进 / lex 字符步进）；
// 3. 同一属性可能是静态常量或关键帧曲线，由 AnimTrack<T> 自身统一承载：
//    - keyframes.empty() 即静态常量（零堆分配，O(1) 求值，序列化为裸字面量）；
//    - !keyframes.empty() 即关键帧曲线（序列化为 {"keyframes": [...]}）；
// 4. 显式类型系统（AnimValueType + AnimValue + EvaluatedValue + ParamSchema），为后续动态
//    Shader / Effect 反射绑定提供编译期与运行期类型保真。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "yacut/export.hpp"

namespace yacut::core {

// ---- 显式值类型枚举（面向动态 Shader/Effect 绑定与无 IO 解析保真） --------

enum class AnimValueType : std::uint8_t {
  f64 = 0,
  i64,
  big_number,
  boolean,
  vec2,
  vec3,
  vec4,
  color_rgba,
  string,
};

YACUT_API std::string_view anim_value_type_name(AnimValueType type) noexcept;
YACUT_API std::optional<AnimValueType> parse_anim_value_type(std::string_view name) noexcept;

// ---- 基础值类型 ----------------------------------------------------------

struct Vec2 {
  double x = 0.0;
  double y = 0.0;

  bool operator==(const Vec2&) const noexcept = default;
};

struct Vec3 {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;

  bool operator==(const Vec3&) const noexcept = default;
};

struct Vec4 {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  double w = 0.0;

  bool operator==(const Vec4&) const noexcept = default;
};

// 显式区分于 Vec4 的颜色类型（默认按 linear_rgba 插值，避免 sRGB 中间发灰）。
struct ColorRGBA {
  float r = 1.0F;
  float g = 1.0F;
  float b = 1.0F;
  float a = 1.0F;

  bool operator==(const ColorRGBA&) const noexcept = default;
};

enum class ColorInterpMode : std::uint8_t {
  linear_rgba = 0,
  oklab = 1,
  hsv = 2,
  srgb = 3,
};

enum class StringInterpMode : std::uint8_t {
  hold = 0,
  prefix = 1,  // UTF-8 码点打字机展开/回退
  edit = 2,    // Levenshtein 最短编辑路径步进
  lex = 3,     // 逐字符码位/ASCII 顺序滚动步进
};

// 任意精度十进制大数（规范化表示：无前导零、无尾随小数零、0 恒为非负），
// 插值在整数域内按高精度比例计算，不经 double 降精度。
struct YACUT_API BigNumber {
  bool negative = false;
  // 去掉小数点后的纯十进制无符号数字串（如 "-12.34" -> negative=true, digits="1234", scale=2）。
  std::string digits = "0";
  std::int32_t scale = 0;

  static std::optional<BigNumber> from_string(std::string_view text);
  static BigNumber from_int64(std::int64_t value);
  std::string to_string() const;
  void normalize();

  static BigNumber lerp(const BigNumber& a, const BigNumber& b, double u);

  bool operator==(const BigNumber&) const noexcept = default;
};

// ---- 通用时间/缓动层（与值类型 T 无关） -----------------------------------

enum class EasingKind : std::uint8_t {
  linear = 0,
  hold,
  ease_in,
  ease_out,
  ease_in_out,
  bezier,   // 归一化比例缓动 [x1, y1, x2, y2]
  handles,  // Value Graph 相对偏移控制柄 (dt, dv)
};

YACUT_API std::string_view easing_kind_name(EasingKind kind) noexcept;
YACUT_API std::optional<EasingKind> parse_easing_kind(std::string_view name) noexcept;

// 归一化 [0,1] 三次贝塞尔求值：给定 x ∈ [0, 1]，求参数 s 使 X(s)=x，返回 Y(s)。
// x1/x2 自动 clamp 到 [0, 1] 保证单调；y1/y2 允许超出 [0, 1]（支持过冲）。
YACUT_API double eval_cubic_bezier_1d(double x1, double y1, double x2, double y2, double x) noexcept;

// Value Graph 4 点三次贝塞尔段求值：直接由真实 (t, v) 控制点求 v(t)。
// p1_t / p2_t 自动 clamp 到 [t0, t1] 保证 t(s) 单调递增。
YACUT_API double eval_cubic_bezier_segment(double t0, double v0, double p1_t, double p1_v, double p2_t,
                                           double p2_v, double t1, double v1, double t) noexcept;

// 通用时间缓动求值：raw_u ∈ [0, 1] -> 缓动进度 u（bezier 允许过冲）。
YACUT_API double eval_easing(EasingKind kind, const std::array<float, 4>& ease, double raw_u) noexcept;

// Vec2 / Vec3 空间贝塞尔路径求值（内置弧长参数化，保证 linear 缓动下沿弧线匀速运动）。
YACUT_API Vec2 eval_spatial_bezier(const Vec2& p0, const Vec2& out_tangent, const Vec2& in_tangent,
                                   const Vec2& p1, double u) noexcept;
YACUT_API Vec3 eval_spatial_bezier(const Vec3& p0, const Vec3& out_tangent, const Vec3& in_tangent,
                                   const Vec3& p1, double u) noexcept;

// ---- 类型特化插值器 ------------------------------------------------------

template <typename T>
struct ValueInterpolator;

template <>
struct ValueInterpolator<double> {
  static double lerp(double a, double b, double u, std::uint8_t /*mode*/ = 0) noexcept {
    return a + (b - a) * u;
  }
};

template <>
struct ValueInterpolator<float> {
  static float lerp(float a, float b, double u, std::uint8_t /*mode*/ = 0) noexcept {
    return static_cast<float>(static_cast<double>(a) +
                              (static_cast<double>(b) - static_cast<double>(a)) * u);
  }
};

template <>
struct ValueInterpolator<std::int64_t> {
  static std::int64_t lerp(std::int64_t a, std::int64_t b, double u,
                           std::uint8_t mode = 0) noexcept {
    if (mode == 1) {
      // mode=1 表示离散 hold
      return u >= 1.0 ? b : a;
    }
    const double delta = static_cast<double>(b - a);
    return a + static_cast<std::int64_t>(std::llround(delta * u));
  }
};

template <>
struct ValueInterpolator<BigNumber> {
  static BigNumber lerp(const BigNumber& a, const BigNumber& b, double u,
                        std::uint8_t /*mode*/ = 0) {
    return BigNumber::lerp(a, b, u);
  }
};

template <>
struct ValueInterpolator<bool> {
  static bool lerp(bool a, bool b, double u, std::uint8_t /*mode*/ = 0) noexcept {
    return u >= 1.0 ? b : a;
  }
};

template <>
struct ValueInterpolator<Vec2> {
  static Vec2 lerp(const Vec2& a, const Vec2& b, double u, std::uint8_t /*mode*/ = 0) noexcept {
    return Vec2{a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u};
  }
};

template <>
struct ValueInterpolator<Vec3> {
  static Vec3 lerp(const Vec3& a, const Vec3& b, double u, std::uint8_t /*mode*/ = 0) noexcept {
    return Vec3{a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, a.z + (b.z - a.z) * u};
  }
};

template <>
struct ValueInterpolator<Vec4> {
  static Vec4 lerp(const Vec4& a, const Vec4& b, double u, std::uint8_t /*mode*/ = 0) noexcept {
    return Vec4{a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, a.z + (b.z - a.z) * u,
                a.w + (b.w - a.w) * u};
  }
};

template <>
struct ValueInterpolator<ColorRGBA> {
  static YACUT_API ColorRGBA lerp(const ColorRGBA& a, const ColorRGBA& b, double u,
                                  std::uint8_t mode = 0) noexcept;
};

template <>
struct ValueInterpolator<std::string> {
  static YACUT_API std::string lerp(const std::string& a, const std::string& b, double u,
                                    std::uint8_t mode = 0);
};

// ---- 空间切线可选存储（仅 Vec2 / Vec3 启用，其余类型零开销） --------------

template <typename T>
struct SpatialTangentStorage {
  bool operator==(const SpatialTangentStorage&) const noexcept = default;
};

template <>
struct SpatialTangentStorage<Vec2> {
  bool has_spatial = false;
  Vec2 in_spatial{};
  Vec2 out_spatial{};

  bool operator==(const SpatialTangentStorage&) const noexcept = default;
};

template <>
struct SpatialTangentStorage<Vec3> {
  bool has_spatial = false;
  Vec3 in_spatial{};
  Vec3 out_spatial{};

  bool operator==(const SpatialTangentStorage&) const noexcept = default;
};

// ---- 泛型关键帧与动画轨道 ------------------------------------------------

template <typename T>
struct AnimKeyframe : SpatialTangentStorage<T> {
  double t = 0.0;  // 域内时间（clip/track: ms；transition: [0, 1]）
  T value{};
  // 段级缓动（描述本帧到下一帧的过渡；最后一帧忽略）
  EasingKind easing = EasingKind::linear;
  std::array<float, 4> ease{0.0F, 0.0F, 1.0F, 1.0F};
  // 点级 Value Graph 相对控制柄（handles 模式：k_i.out_* 与 k_{i+1}.in_* 拼成 4 点贝塞尔）
  double in_dt = 0.0;
  double in_dv = 0.0;
  double out_dt = 0.0;
  double out_dv = 0.0;
  // 类型专属插值策略（如 ColorInterpMode / StringInterpMode）
  std::uint8_t mode = 0;

  bool operator==(const AnimKeyframe& other) const noexcept = default;
};

template <typename T, typename Interpolator = ValueInterpolator<T>>
struct AnimTrack {
  T constant{};
  std::vector<AnimKeyframe<T>> keyframes;  // 空 = 静态常量（零堆分配）

  AnimTrack() = default;
  AnimTrack(T value) : constant(std::move(value)) {}  // NOLINT(google-explicit-constructor)

  static AnimTrack from_keyframes(std::vector<AnimKeyframe<T>> frames) {
    AnimTrack track;
    track.keyframes = std::move(frames);
    track.normalize();
    return track;
  }

  bool is_constant() const noexcept { return keyframes.empty(); }

  void set_constant(T value) {
    constant = std::move(value);
    keyframes.clear();
  }

  // Canonical 规范化：
  // 1. 按 t 稳定排序，同一 t 保留最后一条；
  // 2. clamp bezier x1/x2 到 [0, 1]；
  // 3. 若仅剩 1 帧，折叠为静态常量（>= 2 帧即使值全相等也不折叠，保留用户多点编辑意图）。
  void normalize() {
    if (keyframes.empty()) {
      return;
    }
    std::stable_sort(keyframes.begin(), keyframes.end(),
                     [](const AnimKeyframe<T>& a, const AnimKeyframe<T>& b) noexcept {
                       return a.t < b.t;
                     });
    std::vector<AnimKeyframe<T>> deduped;
    deduped.reserve(keyframes.size());
    for (AnimKeyframe<T>& kf : keyframes) {
      if (kf.easing == EasingKind::bezier) {
        kf.ease[0] = std::clamp(kf.ease[0], 0.0F, 1.0F);
        kf.ease[2] = std::clamp(kf.ease[2], 0.0F, 1.0F);
      }
      if (!deduped.empty() && deduped.back().t == kf.t) {
        deduped.back() = std::move(kf);
      } else {
        deduped.push_back(std::move(kf));
      }
    }
    keyframes = std::move(deduped);
    if (keyframes.size() == 1U) {
      constant = std::move(keyframes.front().value);
      keyframes.clear();
    } else {
      // 保持 constant 与首帧一致，便于默认回退与 canonical 比较。
      constant = keyframes.front().value;
    }
  }

  T eval(double t) const {
    if (keyframes.empty()) {
      return constant;
    }
    if (t <= keyframes.front().t) {
      return keyframes.front().value;
    }
    if (t >= keyframes.back().t) {
      return keyframes.back().value;
    }

    // 查找满足 k0.t <= t < k1.t 的区间
    std::size_t idx = 0;
    if (keyframes.size() <= 8U) {
      for (std::size_t i = 0; i + 1U < keyframes.size(); ++i) {
        if (t < keyframes[i + 1U].t) {
          idx = i;
          break;
        }
      }
    } else {
      const auto it = std::upper_bound(
          keyframes.begin(), keyframes.end(), t,
          [](double time, const AnimKeyframe<T>& kf) noexcept { return time < kf.t; });
      idx = (it == keyframes.begin()) ? 0U : static_cast<std::size_t>(it - keyframes.begin() - 1);
      if (idx + 1U >= keyframes.size()) {
        return keyframes.back().value;
      }
    }

    const AnimKeyframe<T>& k0 = keyframes[idx];
    const AnimKeyframe<T>& k1 = keyframes[idx + 1U];
    if (k0.easing == EasingKind::hold || k1.t <= k0.t) {
      return k0.value;
    }

    // Value Graph 相对手柄模式：连续标量直接在 (t, v) 空间求 4 点三次贝塞尔。
    if constexpr (std::is_floating_point_v<T>) {
      if (k0.easing == EasingKind::handles) {
        const double v = eval_cubic_bezier_segment(
            k0.t, static_cast<double>(k0.value), k0.t + k0.out_dt,
            static_cast<double>(k0.value) + k0.out_dv, k1.t + k1.in_dt,
            static_cast<double>(k1.value) + k1.in_dv, k1.t, static_cast<double>(k1.value), t);
        return static_cast<T>(v);
      }
    }

    const double raw_u = std::clamp((t - k0.t) / (k1.t - k0.t), 0.0, 1.0);
    const double u = eval_easing(k0.easing, k0.ease, raw_u);

    // Vec2 / Vec3 空间运动路径（弧长参数化）
    if constexpr (std::is_same_v<T, Vec2> || std::is_same_v<T, Vec3>) {
      if (k0.has_spatial || k1.has_spatial) {
        const T out_t = k0.has_spatial ? k0.out_spatial : T{};
        const T in_t = k1.has_spatial ? k1.in_spatial : T{};
        return eval_spatial_bezier(k0.value, out_t, in_t, k1.value, u);
      }
    }

    return Interpolator::lerp(k0.value, k1.value, u, k0.mode);
  }

  bool operator==(const AnimTrack& other) const noexcept {
    if (keyframes.empty() && other.keyframes.empty()) {
      return constant == other.constant;
    }
    return keyframes == other.keyframes;
  }
};

// ---- 开放算子参数和类型与 Shader 反射 Schema -----------------------------

using AnimValue =
    std::variant<AnimTrack<double>, AnimTrack<std::int64_t>, AnimTrack<BigNumber>, AnimTrack<bool>,
                 AnimTrack<Vec2>, AnimTrack<Vec3>, AnimTrack<Vec4>, AnimTrack<ColorRGBA>,
                 AnimTrack<std::string>>;

using EvaluatedValue = std::variant<double, std::int64_t, BigNumber, bool, Vec2, Vec3, Vec4,
                                    ColorRGBA, std::string>;

YACUT_API AnimValueType anim_value_type(const AnimValue& value) noexcept;
YACUT_API AnimValueType evaluated_value_type(const EvaluatedValue& value) noexcept;
YACUT_API EvaluatedValue eval_anim_value(const AnimValue& value, double t);

// Shader / Effect 参数反射描述（供后续动态 EffectBinder 校验与 Uniform Buffer 打包）。
struct ParamSchema {
  std::string name;
  AnimValueType type = AnimValueType::f64;
  EvaluatedValue default_value = 0.0;
  std::uint32_t binding_slot = 0;
  std::uint32_t uniform_offset = 0;

  bool operator==(const ParamSchema&) const noexcept = default;
};

}  // namespace yacut::core
