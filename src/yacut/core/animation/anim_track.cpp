// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/animation/anim_track.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace yacut::core {
namespace {

// ---- 三次贝塞尔核心数学 --------------------------------------------------

inline double cubic_eval(double p0, double p1, double p2, double p3, double s) noexcept {
  const double inv = 1.0 - s;
  return inv * inv * inv * p0 + 3.0 * inv * inv * s * p1 + 3.0 * inv * s * s * p2 +
         s * s * s * p3;
}

inline double cubic_deriv(double p0, double p1, double p2, double p3, double s) noexcept {
  const double inv = 1.0 - s;
  return 3.0 * inv * inv * (p1 - p0) + 6.0 * inv * s * (p2 - p1) + 3.0 * s * s * (p3 - p2);
}

// 求解单调三次多项式 B(s) = target，其中 p0 <= p1, p2 <= p3 且 target ∈ [p0, p3]。
double solve_monotone_cubic(double p0, double p1, double p2, double p3, double target) noexcept {
  if (target <= p0) {
    return 0.0;
  }
  if (target >= p3) {
    return 1.0;
  }
  const double span = p3 - p0;
  if (span <= 0.0) {
    return 0.0;
  }
  double lo = 0.0;
  double hi = 1.0;
  double s = (target - p0) / span;

  // Newton-Raphson 迭代（6 次），随时收缩 [lo, hi] 并在导数退化时无缝切换二分。
  for (int i = 0; i < 6; ++i) {
    const double val = cubic_eval(p0, p1, p2, p3, s) - target;
    if (std::fabs(val) <= 1e-7 * span) {
      return s;
    }
    if (val < 0.0) {
      lo = s;
    } else {
      hi = s;
    }
    const double d = cubic_deriv(p0, p1, p2, p3, s);
    if (std::fabs(d) <= 1e-9 * span) {
      break;
    }
    const double next = s - val / d;
    if (next <= lo || next >= hi) {
      s = 0.5 * (lo + hi);
    } else {
      s = next;
    }
  }

  // 二分兜底，绝对收敛。
  for (int i = 0; i < 12; ++i) {
    const double val = cubic_eval(p0, p1, p2, p3, s) - target;
    if (std::fabs(val) <= 1e-7 * span) {
      return s;
    }
    if (val < 0.0) {
      lo = s;
    } else {
      hi = s;
    }
    s = 0.5 * (lo + hi);
  }
  return s;
}

// ---- BigNumber 无符号十进制大整数辅助 ------------------------------------

std::string strip_leading_zeros(std::string s) {
  std::size_t pos = 0;
  while (pos + 1U < s.size() && s[pos] == '0') {
    ++pos;
  }
  if (pos > 0U) {
    s.erase(0, pos);
  }
  return s.empty() ? std::string("0") : s;
}

int cmp_uint(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return a.size() < b.size() ? -1 : 1;
  }
  if (a == b) {
    return 0;
  }
  return a < b ? -1 : 1;
}

std::string add_uint(std::string_view a, std::string_view b) {
  std::string out;
  out.reserve(std::max(a.size(), b.size()) + 1U);
  std::size_t i = a.size();
  std::size_t j = b.size();
  int carry = 0;
  while (i > 0U || j > 0U || carry > 0) {
    int sum = carry;
    if (i > 0U) {
      sum += a[--i] - '0';
    }
    if (j > 0U) {
      sum += b[--j] - '0';
    }
    out.push_back(static_cast<char>('0' + (sum % 10)));
    carry = sum / 10;
  }
  std::reverse(out.begin(), out.end());
  return strip_leading_zeros(std::move(out));
}

// 要求 a >= b
std::string sub_uint(std::string_view a, std::string_view b) {
  std::string out;
  out.reserve(a.size());
  std::size_t i = a.size();
  std::size_t j = b.size();
  int borrow = 0;
  while (i > 0U) {
    int diff = (a[--i] - '0') - borrow;
    if (j > 0U) {
      diff -= (b[--j] - '0');
    }
    if (diff < 0) {
      diff += 10;
      borrow = 1;
    } else {
      borrow = 0;
    }
    out.push_back(static_cast<char>('0' + diff));
  }
  std::reverse(out.begin(), out.end());
  return strip_leading_zeros(std::move(out));
}

std::string mul_uint_u64(std::string_view a, std::uint64_t factor) {
  if (factor == 0U || a == "0") {
    return "0";
  }
  std::string out;
  out.reserve(a.size() + 20U);
  std::uint64_t carry = 0;
  for (std::size_t i = a.size(); i > 0U; --i) {
    const std::uint64_t prod = static_cast<std::uint64_t>(a[i - 1U] - '0') * factor + carry;
    out.push_back(static_cast<char>('0' + (prod % 10U)));
    carry = prod / 10U;
  }
  while (carry > 0U) {
    out.push_back(static_cast<char>('0' + (carry % 10U)));
    carry /= 10U;
  }
  std::reverse(out.begin(), out.end());
  return strip_leading_zeros(std::move(out));
}

// 除以 10^shift 并四舍五入（half away from zero）。
std::string div_pow10_round(std::string_view a, std::size_t shift) {
  if (shift == 0U) {
    return std::string(a);
  }
  if (a.size() < shift) {
    return "0";
  }
  const std::size_t cut = a.size() - shift;
  std::string quot = cut == 0U ? std::string("0") : std::string(a.substr(0, cut));
  const bool round_up = (a[cut] >= '5');
  if (round_up) {
    quot = add_uint(quot, "1");
  }
  return strip_leading_zeros(std::move(quot));
}

struct SignedBigInt {
  bool negative = false;
  std::string mag = "0";

  void normalize() {
    mag = strip_leading_zeros(std::move(mag));
    if (mag == "0") {
      negative = false;
    }
  }
};

SignedBigInt add_signed(const SignedBigInt& a, const SignedBigInt& b) {
  SignedBigInt r;
  if (a.negative == b.negative) {
    r.negative = a.negative;
    r.mag = add_uint(a.mag, b.mag);
  } else {
    const int c = cmp_uint(a.mag, b.mag);
    if (c == 0) {
      r.negative = false;
      r.mag = "0";
    } else if (c > 0) {
      r.negative = a.negative;
      r.mag = sub_uint(a.mag, b.mag);
    } else {
      r.negative = b.negative;
      r.mag = sub_uint(b.mag, a.mag);
    }
  }
  r.normalize();
  return r;
}

SignedBigInt sub_signed(const SignedBigInt& a, const SignedBigInt& b) {
  SignedBigInt neg_b = b;
  neg_b.negative = !neg_b.negative;
  neg_b.normalize();
  return add_signed(a, neg_b);
}

// ---- 颜色空间转换（sRGB <-> Linear / Oklab / HSV） -----------------------

float srgb_to_linear(float c) noexcept {
  const float x = std::clamp(c, 0.0F, 1.0F);
  return x <= 0.04045F ? (x / 12.92F) : std::pow((x + 0.055F) / 1.055F, 2.4F);
}

float linear_to_srgb(float c) noexcept {
  const float x = std::clamp(c, 0.0F, 1.0F);
  return x <= 0.0031308F ? (12.92F * x) : (1.055F * std::pow(x, 1.0F / 2.4F) - 0.055F);
}

struct Oklab {
  float L = 0.0F;
  float a = 0.0F;
  float b = 0.0F;
};

Oklab linear_rgb_to_oklab(float r, float g, float b) noexcept {
  const float l = 0.4122214708F * r + 0.5363325363F * g + 0.0514459929F * b;
  const float m = 0.2119034982F * r + 0.6806995451F * g + 0.1073969566F * b;
  const float s = 0.0883024619F * r + 0.2817188376F * g + 0.6299787005F * b;
  const float l_ = std::cbrt(std::max(0.0F, l));
  const float m_ = std::cbrt(std::max(0.0F, m));
  const float s_ = std::cbrt(std::max(0.0F, s));
  return Oklab{
      0.2104542553F * l_ + 0.7936177850F * m_ - 0.0040720468F * s_,
      1.9779984951F * l_ - 2.4285922050F * m_ + 0.4505937099F * s_,
      0.0259040371F * l_ + 0.7827717662F * m_ - 0.8086757660F * s_,
  };
}

void oklab_to_linear_rgb(Oklab c, float& r, float& g, float& b) noexcept {
  const float l_ = c.L + 0.3963377774F * c.a + 0.2158037573F * c.b;
  const float m_ = c.L - 0.1055613458F * c.a - 0.0638541728F * c.b;
  const float s_ = c.L - 0.0894841775F * c.a - 1.2914855480F * c.b;
  const float l = l_ * l_ * l_;
  const float m = m_ * m_ * m_;
  const float s = s_ * s_ * s_;
  r = +4.0767416621F * l - 3.3077115913F * m + 0.2309699292F * s;
  g = -1.2684380046F * l + 2.6097574011F * m - 0.3413193965F * s;
  b = -0.0041960863F * l - 0.7034186147F * m + 1.7076147010F * s;
}

struct Hsv {
  float h = 0.0F;  // [0, 1)
  float s = 0.0F;
  float v = 0.0F;
};

Hsv rgb_to_hsv(float r, float g, float b) noexcept {
  const float max_c = std::max({r, g, b});
  const float min_c = std::min({r, g, b});
  const float delta = max_c - min_c;
  Hsv out{};
  out.v = max_c;
  out.s = (max_c > 1e-6F) ? (delta / max_c) : 0.0F;
  if (delta <= 1e-6F) {
    out.h = 0.0F;
  } else if (max_c == r) {
    out.h = std::fmod((g - b) / delta + 6.0F, 6.0F) / 6.0F;
  } else if (max_c == g) {
    out.h = ((b - r) / delta + 2.0F) / 6.0F;
  } else {
    out.h = ((r - g) / delta + 4.0F) / 6.0F;
  }
  return out;
}

void hsv_to_rgb(Hsv c, float& r, float& g, float& b) noexcept {
  const float h6 = std::fmod(std::fmod(c.h, 1.0F) + 1.0F, 1.0F) * 6.0F;
  const int sector = static_cast<int>(std::floor(h6)) % 6;
  const float f = h6 - std::floor(h6);
  const float p = c.v * (1.0F - c.s);
  const float q = c.v * (1.0F - f * c.s);
  const float t = c.v * (1.0F - (1.0F - f) * c.s);
  switch (sector) {
    case 0: r = c.v; g = t; b = p; break;
    case 1: r = q; g = c.v; b = p; break;
    case 2: r = p; g = c.v; b = t; break;
    case 3: r = p; g = q; b = c.v; break;
    case 4: r = t; g = p; b = c.v; break;
    default: r = c.v; g = p; b = q; break;
  }
}

// ---- UTF-8 码点拆分与重组（供 string prefix/edit/lex 插值使用） ----------

std::vector<std::uint32_t> utf8_to_codepoints(std::string_view s) {
  std::vector<std::uint32_t> cps;
  std::size_t i = 0;
  while (i < s.size()) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if ((b0 & 0x80U) == 0U) {
      cps.push_back(b0);
      ++i;
    } else if ((b0 & 0xE0U) == 0xC0U && i + 1U < s.size()) {
      const auto b1 = static_cast<unsigned char>(s[i + 1U]);
      cps.push_back(((b0 & 0x1FU) << 6U) | (b1 & 0x3FU));
      i += 2U;
    } else if ((b0 & 0xF0U) == 0xE0U && i + 2U < s.size()) {
      const auto b1 = static_cast<unsigned char>(s[i + 1U]);
      const auto b2 = static_cast<unsigned char>(s[i + 2U]);
      cps.push_back(((b0 & 0x0FU) << 12U) | ((b1 & 0x3FU) << 6U) | (b2 & 0x3FU));
      i += 3U;
    } else if ((b0 & 0xF8U) == 0xF0U && i + 3U < s.size()) {
      const auto b1 = static_cast<unsigned char>(s[i + 1U]);
      const auto b2 = static_cast<unsigned char>(s[i + 2U]);
      const auto b3 = static_cast<unsigned char>(s[i + 3U]);
      cps.push_back(((b0 & 0x07U) << 18U) | ((b1 & 0x3FU) << 12U) | ((b2 & 0x3FU) << 6U) |
                    (b3 & 0x3FU));
      i += 4U;
    } else {
      cps.push_back(b0);
      ++i;
    }
  }
  return cps;
}

std::string codepoints_to_utf8(const std::vector<std::uint32_t>& cps) {
  std::string out;
  out.reserve(cps.size());
  for (std::uint32_t cp : cps) {
    if (cp <= 0x7FU) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
      out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
      out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
      out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
      out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
      out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
      out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
  }
  return out;
}

std::string string_lerp_prefix(const std::string& a, const std::string& b, double u) {
  const auto ca = utf8_to_codepoints(a);
  const auto cb = utf8_to_codepoints(b);
  std::size_t common = 0;
  while (common < ca.size() && common < cb.size() && ca[common] == cb[common]) {
    ++common;
  }
  const std::size_t del_steps = ca.size() - common;
  const std::size_t ins_steps = cb.size() - common;
  const std::size_t total = del_steps + ins_steps;
  if (total == 0U) {
    return a;
  }
  const auto step = static_cast<std::size_t>(
      std::llround(std::clamp(u, 0.0, 1.0) * static_cast<double>(total)));
  if (step <= del_steps) {
    std::vector<std::uint32_t> res(ca.begin(), ca.begin() + static_cast<std::ptrdiff_t>(ca.size() - step));
    return codepoints_to_utf8(res);
  }
  const std::size_t added = step - del_steps;
  std::vector<std::uint32_t> res(cb.begin(), cb.begin() + static_cast<std::ptrdiff_t>(common + added));
  return codepoints_to_utf8(res);
}

std::string string_lerp_edit(const std::string& a, const std::string& b, double u) {
  const auto ca = utf8_to_codepoints(a);
  const auto cb = utf8_to_codepoints(b);
  const std::size_t m = ca.size();
  const std::size_t n = cb.size();
  std::vector<std::size_t> dp((m + 1U) * (n + 1U), 0U);
  auto at = [&](std::size_t i, std::size_t j) -> std::size_t& { return dp[i * (n + 1U) + j]; };
  for (std::size_t i = 0; i <= m; ++i) at(i, 0) = i;
  for (std::size_t j = 0; j <= n; ++j) at(0, j) = j;
  for (std::size_t i = 1; i <= m; ++i) {
    for (std::size_t j = 1; j <= n; ++j) {
      const std::size_t cost = (ca[i - 1U] == cb[j - 1U]) ? 0U : 1U;
      at(i, j) = std::min({at(i - 1U, j) + 1U, at(i, j - 1U) + 1U, at(i - 1U, j - 1U) + cost});
    }
  }
  const std::size_t dist = at(m, n);
  if (dist == 0U) {
    return a;
  }
  const auto target_steps = static_cast<std::size_t>(
      std::llround(std::clamp(u, 0.0, 1.0) * static_cast<double>(dist)));
  if (target_steps == 0U) {
    return a;
  }
  if (target_steps >= dist) {
    return b;
  }

  // 回溯最短编辑脚本（从左到右按序应用前 target_steps 步）
  enum class Op : std::uint8_t { keep, sub, ins, del };
  struct Step {
    Op op;
    std::uint32_t ch;
  };
  std::vector<Step> script;
  std::size_t i = m;
  std::size_t j = n;
  while (i > 0U || j > 0U) {
    if (i > 0U && j > 0U && ca[i - 1U] == cb[j - 1U] && at(i, j) == at(i - 1U, j - 1U)) {
      script.push_back(Step{Op::keep, ca[i - 1U]});
      --i;
      --j;
    } else if (i > 0U && j > 0U && at(i, j) == at(i - 1U, j - 1U) + 1U) {
      script.push_back(Step{Op::sub, cb[j - 1U]});
      --i;
      --j;
    } else if (j > 0U && at(i, j) == at(i, j - 1U) + 1U) {
      script.push_back(Step{Op::ins, cb[j - 1U]});
      --j;
    } else {
      script.push_back(Step{Op::del, ca[i - 1U]});
      --i;
    }
  }
  std::reverse(script.begin(), script.end());

  std::vector<std::uint32_t> out;
  out.reserve(std::max(m, n));
  std::size_t applied = 0;
  std::size_t src_idx = 0;
  for (const Step& st : script) {
    switch (st.op) {
      case Op::keep:
        out.push_back(st.ch);
        ++src_idx;
        break;
      case Op::sub:
        if (applied < target_steps) {
          out.push_back(st.ch);
          ++applied;
        } else if (src_idx < ca.size()) {
          out.push_back(ca[src_idx]);
        }
        ++src_idx;
        break;
      case Op::ins:
        if (applied < target_steps) {
          out.push_back(st.ch);
          ++applied;
        }
        break;
      case Op::del:
        if (applied < target_steps) {
          ++applied;
        } else if (src_idx < ca.size()) {
          out.push_back(ca[src_idx]);
        }
        ++src_idx;
        break;
    }
  }
  return codepoints_to_utf8(out);
}

std::string string_lerp_lex(const std::string& a, const std::string& b, double u) {
  const double cu = std::clamp(u, 0.0, 1.0);
  const auto ca = utf8_to_codepoints(a);
  const auto cb = utf8_to_codepoints(b);
  const std::size_t len = static_cast<std::size_t>(
      std::llround(static_cast<double>(ca.size()) +
                   static_cast<double>(static_cast<std::ptrdiff_t>(cb.size()) -
                                       static_cast<std::ptrdiff_t>(ca.size())) *
                       cu));
  std::vector<std::uint32_t> out;
  out.reserve(len);
  for (std::size_t i = 0; i < len; ++i) {
    const std::uint32_t c0 = (i < ca.size()) ? ca[i] : static_cast<std::uint32_t>(' ');
    const std::uint32_t c1 = (i < cb.size()) ? cb[i] : static_cast<std::uint32_t>(' ');
    const auto interp = static_cast<std::int64_t>(c0) +
                        std::llround(static_cast<double>(static_cast<std::int64_t>(c1) -
                                                         static_cast<std::int64_t>(c0)) *
                                     cu);
    out.push_back(static_cast<std::uint32_t>(std::max<std::int64_t>(0, interp)));
  }
  return codepoints_to_utf8(out);
}

}  // namespace

// ---- 类型名与缓动名映射 --------------------------------------------------

std::string_view anim_value_type_name(AnimValueType type) noexcept {
  switch (type) {
    case AnimValueType::f64: return "f64";
    case AnimValueType::i64: return "i64";
    case AnimValueType::big_number: return "bignumber";
    case AnimValueType::boolean: return "bool";
    case AnimValueType::vec2: return "vec2";
    case AnimValueType::vec3: return "vec3";
    case AnimValueType::vec4: return "vec4";
    case AnimValueType::color_rgba: return "rgba";
    case AnimValueType::string: return "string";
  }
  return "f64";
}

std::optional<AnimValueType> parse_anim_value_type(std::string_view name) noexcept {
  if (name == "f64" || name == "float" || name == "double") return AnimValueType::f64;
  if (name == "i64" || name == "int" || name == "int64") return AnimValueType::i64;
  if (name == "bignumber" || name == "big_number") return AnimValueType::big_number;
  if (name == "bool" || name == "boolean") return AnimValueType::boolean;
  if (name == "vec2") return AnimValueType::vec2;
  if (name == "vec3") return AnimValueType::vec3;
  if (name == "vec4") return AnimValueType::vec4;
  if (name == "rgba" || name == "color_rgba" || name == "color") return AnimValueType::color_rgba;
  if (name == "string") return AnimValueType::string;
  return std::nullopt;
}

std::string_view easing_kind_name(EasingKind kind) noexcept {
  switch (kind) {
    case EasingKind::linear: return "linear";
    case EasingKind::hold: return "hold";
    case EasingKind::ease_in: return "ease_in";
    case EasingKind::ease_out: return "ease_out";
    case EasingKind::ease_in_out: return "ease_in_out";
    case EasingKind::bezier: return "bezier";
    case EasingKind::handles: return "handles";
  }
  return "linear";
}

std::optional<EasingKind> parse_easing_kind(std::string_view name) noexcept {
  if (name == "linear") return EasingKind::linear;
  if (name == "hold") return EasingKind::hold;
  if (name == "ease_in") return EasingKind::ease_in;
  if (name == "ease_out") return EasingKind::ease_out;
  if (name == "ease_in_out") return EasingKind::ease_in_out;
  if (name == "bezier") return EasingKind::bezier;
  if (name == "handles") return EasingKind::handles;
  return std::nullopt;
}

// ---- BigNumber 实现 ------------------------------------------------------

void BigNumber::normalize() {
  if (scale < 0) {
    digits.append(static_cast<std::size_t>(-scale), '0');
    scale = 0;
  }
  digits = strip_leading_zeros(std::move(digits));
  while (scale > 0 && digits.size() > 1U && digits.back() == '0') {
    digits.pop_back();
    --scale;
  }
  if (digits == "0") {
    negative = false;
    scale = 0;
  }
}

std::optional<BigNumber> BigNumber::from_string(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::size_t pos = 0;
  bool neg = false;
  if (text[pos] == '-') {
    neg = true;
    ++pos;
  } else if (text[pos] == '+') {
    ++pos;
  }
  if (pos >= text.size()) {
    return std::nullopt;
  }

  std::string raw_digits;
  raw_digits.reserve(text.size() - pos);
  bool seen_dot = false;
  std::int32_t frac_digits = 0;
  for (; pos < text.size(); ++pos) {
    const char ch = text[pos];
    if (ch == '.') {
      if (seen_dot) {
        return std::nullopt;
      }
      seen_dot = true;
    } else if (ch >= '0' && ch <= '9') {
      raw_digits.push_back(ch);
      if (seen_dot) {
        ++frac_digits;
      }
    } else {
      return std::nullopt;
    }
  }
  if (raw_digits.empty()) {
    return std::nullopt;
  }
  BigNumber num;
  num.negative = neg;
  num.digits = std::move(raw_digits);
  num.scale = frac_digits;
  num.normalize();
  return num;
}

BigNumber BigNumber::from_int64(std::int64_t value) {
  BigNumber num;
  if (value < 0) {
    num.negative = true;
    // 避免 INT64_MIN 溢出
    const auto mag = static_cast<std::uint64_t>(-(value + 1)) + 1ULL;
    num.digits = std::to_string(mag);
  } else {
    num.digits = std::to_string(value);
  }
  num.scale = 0;
  num.normalize();
  return num;
}

std::string BigNumber::to_string() const {
  if (digits == "0") {
    return "0";
  }
  std::string out;
  if (negative) {
    out.push_back('-');
  }
  if (scale <= 0) {
    out.append(digits);
    return out;
  }
  const auto sc = static_cast<std::size_t>(scale);
  if (digits.size() <= sc) {
    out.append("0.");
    out.append(sc - digits.size(), '0');
    out.append(digits);
  } else {
    const std::size_t split = digits.size() - sc;
    out.append(digits, 0, split);
    out.push_back('.');
    out.append(digits, split, sc);
  }
  return out;
}

BigNumber BigNumber::lerp(const BigNumber& a, const BigNumber& b, double u) {
  if (u <= 0.0) {
    return a;
  }
  if (u >= 1.0) {
    return b;
  }
  const std::int32_t common_scale = std::max(a.scale, b.scale);
  SignedBigInt sa{a.negative, a.digits + std::string(static_cast<std::size_t>(common_scale - a.scale), '0')};
  SignedBigInt sb{b.negative, b.digits + std::string(static_cast<std::size_t>(common_scale - b.scale), '0')};
  sa.normalize();
  sb.normalize();

  const SignedBigInt diff = sub_signed(sb, sa);
  if (diff.mag == "0") {
    return a;
  }

  // 用 10^9 精度定点数表示 u，在十进制大整数域内做精确乘法与舍入。
  constexpr std::size_t kPrecisionDigits = 9U;
  constexpr double kPrecisionScale = 1e9;
  const bool u_neg = (u < 0.0);
  const auto u_fixed = static_cast<std::uint64_t>(std::llround(std::fabs(u) * kPrecisionScale));

  SignedBigInt delta;
  delta.negative = (diff.negative != u_neg);
  delta.mag = div_pow10_round(mul_uint_u64(diff.mag, u_fixed), kPrecisionDigits);
  delta.normalize();

  const SignedBigInt sum = add_signed(sa, delta);
  BigNumber out;
  out.negative = sum.negative;
  out.digits = sum.mag;
  out.scale = common_scale;
  out.normalize();
  return out;
}

// ---- 缓动与贝塞尔求值 ----------------------------------------------------

double eval_cubic_bezier_1d(double x1, double y1, double x2, double y2, double x) noexcept {
  if (x <= 0.0) {
    return 0.0;
  }
  if (x >= 1.0) {
    return 1.0;
  }
  const double cx1 = std::clamp(x1, 0.0, 1.0);
  const double cx2 = std::clamp(x2, 0.0, 1.0);
  const double s = solve_monotone_cubic(0.0, cx1, cx2, 1.0, x);
  return cubic_eval(0.0, y1, y2, 1.0, s);
}

double eval_cubic_bezier_segment(double t0, double v0, double p1_t, double p1_v, double p2_t,
                                 double p2_v, double t1, double v1, double t) noexcept {
  if (t <= t0 || t1 <= t0) {
    return v0;
  }
  if (t >= t1) {
    return v1;
  }
  const double ct1 = std::clamp(p1_t, t0, t1);
  const double ct2 = std::clamp(p2_t, t0, t1);
  const double s = solve_monotone_cubic(t0, ct1, ct2, t1, t);
  return cubic_eval(v0, p1_v, p2_v, v1, s);
}

double eval_easing(EasingKind kind, const std::array<float, 4>& ease, double raw_u) noexcept {
  const double u = std::clamp(raw_u, 0.0, 1.0);
  switch (kind) {
    case EasingKind::linear:
    case EasingKind::handles:
      return u;
    case EasingKind::hold:
      return u >= 1.0 ? 1.0 : 0.0;
    case EasingKind::ease_in:
      return eval_cubic_bezier_1d(0.42, 0.0, 1.0, 1.0, u);
    case EasingKind::ease_out:
      return eval_cubic_bezier_1d(0.0, 0.0, 0.58, 1.0, u);
    case EasingKind::ease_in_out:
      return eval_cubic_bezier_1d(0.42, 0.0, 0.58, 1.0, u);
    case EasingKind::bezier:
      return eval_cubic_bezier_1d(ease[0], ease[1], ease[2], ease[3], u);
  }
  return u;
}

// ---- Vec2 / Vec3 空间贝塞尔路径（32 段弧长参数化） -----------------------

Vec2 eval_spatial_bezier(const Vec2& p0, const Vec2& out_tangent, const Vec2& in_tangent,
                         const Vec2& p1, double u) noexcept {
  const double cu = std::clamp(u, 0.0, 1.0);
  if (cu <= 0.0) return p0;
  if (cu >= 1.0) return p1;

  const Vec2 c1{p0.x + out_tangent.x, p0.y + out_tangent.y};
  const Vec2 c2{p1.x + in_tangent.x, p1.y + in_tangent.y};

  constexpr std::size_t kSamples = 32U;
  std::array<double, kSamples + 1U> arc{};
  Vec2 prev = p0;
  for (std::size_t i = 1U; i <= kSamples; ++i) {
    const double s = static_cast<double>(i) / static_cast<double>(kSamples);
    const Vec2 cur{cubic_eval(p0.x, c1.x, c2.x, p1.x, s),
                   cubic_eval(p0.y, c1.y, c2.y, p1.y, s)};
    arc[i] = arc[i - 1U] + std::hypot(cur.x - prev.x, cur.y - prev.y);
    prev = cur;
  }
  const double total_len = arc[kSamples];
  if (total_len <= 1e-12) {
    return Vec2{p0.x + (p1.x - p0.x) * cu, p0.y + (p1.y - p0.y) * cu};
  }
  const double target = cu * total_len;
  const auto it = std::upper_bound(arc.begin(), arc.end(), target);
  const std::size_t idx =
      (it == arc.begin()) ? 0U : std::min<std::size_t>(kSamples - 1U, static_cast<std::size_t>(it - arc.begin() - 1));
  const double seg_len = arc[idx + 1U] - arc[idx];
  const double frac = seg_len > 1e-12 ? (target - arc[idx]) / seg_len : 0.0;
  const double s = (static_cast<double>(idx) + frac) / static_cast<double>(kSamples);
  return Vec2{cubic_eval(p0.x, c1.x, c2.x, p1.x, s), cubic_eval(p0.y, c1.y, c2.y, p1.y, s)};
}

Vec3 eval_spatial_bezier(const Vec3& p0, const Vec3& out_tangent, const Vec3& in_tangent,
                         const Vec3& p1, double u) noexcept {
  const double cu = std::clamp(u, 0.0, 1.0);
  if (cu <= 0.0) return p0;
  if (cu >= 1.0) return p1;

  const Vec3 c1{p0.x + out_tangent.x, p0.y + out_tangent.y, p0.z + out_tangent.z};
  const Vec3 c2{p1.x + in_tangent.x, p1.y + in_tangent.y, p1.z + in_tangent.z};

  constexpr std::size_t kSamples = 32U;
  std::array<double, kSamples + 1U> arc{};
  Vec3 prev = p0;
  for (std::size_t i = 1U; i <= kSamples; ++i) {
    const double s = static_cast<double>(i) / static_cast<double>(kSamples);
    const Vec3 cur{cubic_eval(p0.x, c1.x, c2.x, p1.x, s),
                   cubic_eval(p0.y, c1.y, c2.y, p1.y, s),
                   cubic_eval(p0.z, c1.z, c2.z, p1.z, s)};
    const double dx = cur.x - prev.x;
    const double dy = cur.y - prev.y;
    const double dz = cur.z - prev.z;
    arc[i] = arc[i - 1U] + std::sqrt(dx * dx + dy * dy + dz * dz);
    prev = cur;
  }
  const double total_len = arc[kSamples];
  if (total_len <= 1e-12) {
    return Vec3{p0.x + (p1.x - p0.x) * cu, p0.y + (p1.y - p0.y) * cu, p0.z + (p1.z - p0.z) * cu};
  }
  const double target = cu * total_len;
  const auto it = std::upper_bound(arc.begin(), arc.end(), target);
  const std::size_t idx =
      (it == arc.begin()) ? 0U : std::min<std::size_t>(kSamples - 1U, static_cast<std::size_t>(it - arc.begin() - 1));
  const double seg_len = arc[idx + 1U] - arc[idx];
  const double frac = seg_len > 1e-12 ? (target - arc[idx]) / seg_len : 0.0;
  const double s = (static_cast<double>(idx) + frac) / static_cast<double>(kSamples);
  return Vec3{cubic_eval(p0.x, c1.x, c2.x, p1.x, s), cubic_eval(p0.y, c1.y, c2.y, p1.y, s),
              cubic_eval(p0.z, c1.z, c2.z, p1.z, s)};
}

// ---- ColorRGBA 与 std::string 特化插值 -----------------------------------

ColorRGBA ValueInterpolator<ColorRGBA>::lerp(const ColorRGBA& a, const ColorRGBA& b, double u,
                                             std::uint8_t mode) noexcept {
  const float fu = static_cast<float>(std::clamp(u, 0.0, 1.0));
  const float alpha = a.a + (b.a - a.a) * fu;
  const auto color_mode = static_cast<ColorInterpMode>(mode);

  if (color_mode == ColorInterpMode::srgb) {
    return ColorRGBA{
        a.r + (b.r - a.r) * fu,
        a.g + (b.g - a.g) * fu,
        a.b + (b.b - a.b) * fu,
        alpha,
    };
  }
  if (color_mode == ColorInterpMode::hsv) {
    const Hsv ha = rgb_to_hsv(a.r, a.g, a.b);
    const Hsv hb = rgb_to_hsv(b.r, b.g, b.b);
    float dh = hb.h - ha.h;
    if (dh > 0.5F) dh -= 1.0F;
    if (dh < -0.5F) dh += 1.0F;
    const Hsv hc{ha.h + dh * fu, ha.s + (hb.s - ha.s) * fu, ha.v + (hb.v - ha.v) * fu};
    float r = 0.0F;
    float g = 0.0F;
    float bl = 0.0F;
    hsv_to_rgb(hc, r, g, bl);
    return ColorRGBA{r, g, bl, alpha};
  }

  const float ar = srgb_to_linear(a.r);
  const float ag = srgb_to_linear(a.g);
  const float ab = srgb_to_linear(a.b);
  const float br = srgb_to_linear(b.r);
  const float bg = srgb_to_linear(b.g);
  const float bb = srgb_to_linear(b.b);

  if (color_mode == ColorInterpMode::oklab) {
    const Oklab oa = linear_rgb_to_oklab(ar, ag, ab);
    const Oklab ob = linear_rgb_to_oklab(br, bg, bb);
    const Oklab oc{oa.L + (ob.L - oa.L) * fu, oa.a + (ob.a - oa.a) * fu,
                   oa.b + (ob.b - oa.b) * fu};
    float r = 0.0F;
    float g = 0.0F;
    float bl = 0.0F;
    oklab_to_linear_rgb(oc, r, g, bl);
    return ColorRGBA{linear_to_srgb(r), linear_to_srgb(g), linear_to_srgb(bl), alpha};
  }

  // 默认：linear_rgba
  return ColorRGBA{
      linear_to_srgb(ar + (br - ar) * fu),
      linear_to_srgb(ag + (bg - ag) * fu),
      linear_to_srgb(ab + (bb - ab) * fu),
      alpha,
  };
}

std::string ValueInterpolator<std::string>::lerp(const std::string& a, const std::string& b,
                                                 double u, std::uint8_t mode) {
  switch (static_cast<StringInterpMode>(mode)) {
    case StringInterpMode::prefix:
      return string_lerp_prefix(a, b, u);
    case StringInterpMode::edit:
      return string_lerp_edit(a, b, u);
    case StringInterpMode::lex:
      return string_lerp_lex(a, b, u);
    case StringInterpMode::hold:
    default:
      return u >= 1.0 ? b : a;
  }
}

// ---- AnimValue 辅助 ------------------------------------------------------

AnimValueType anim_value_type(const AnimValue& value) noexcept {
  return static_cast<AnimValueType>(value.index());
}

AnimValueType evaluated_value_type(const EvaluatedValue& value) noexcept {
  return static_cast<AnimValueType>(value.index());
}

EvaluatedValue eval_anim_value(const AnimValue& value, double t) {
  return std::visit(
      [t](const auto& track) -> EvaluatedValue { return EvaluatedValue{track.eval(t)}; }, value);
}

}  // namespace yacut::core
