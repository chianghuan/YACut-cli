// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/icc_profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "yacut/core/color_math.hpp"

namespace yacut::core::icc {

namespace {

constexpr std::uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) << 24U) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 16U) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 8U) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(d));
}

constexpr std::uint32_t kSigAcsp = make_fourcc('a', 'c', 's', 'p');
constexpr std::uint32_t kSigRgb = make_fourcc('R', 'G', 'B', ' ');
constexpr std::uint32_t kSigXyz = make_fourcc('X', 'Y', 'Z', ' ');
constexpr std::uint32_t kSigCurv = make_fourcc('c', 'u', 'r', 'v');
constexpr std::uint32_t kSigPara = make_fourcc('p', 'a', 'r', 'a');

constexpr std::uint32_t kTagRXYZ = make_fourcc('r', 'X', 'Y', 'Z');
constexpr std::uint32_t kTagGXYZ = make_fourcc('g', 'X', 'Y', 'Z');
constexpr std::uint32_t kTagBXYZ = make_fourcc('b', 'X', 'Y', 'Z');
constexpr std::uint32_t kTagRTRC = make_fourcc('r', 'T', 'R', 'C');
constexpr std::uint32_t kTagGTRC = make_fourcc('g', 'T', 'R', 'C');
constexpr std::uint32_t kTagBTRC = make_fourcc('b', 'T', 'R', 'C');

std::uint16_t read_u16_be(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8U) |
                                    static_cast<std::uint16_t>(p[1]));
}

std::uint32_t read_u32_be(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24U) |
         (static_cast<std::uint32_t>(p[1]) << 16U) |
         (static_cast<std::uint32_t>(p[2]) << 8U) |
         static_cast<std::uint32_t>(p[3]);
}

double read_s15_fixed16(const std::uint8_t* p) noexcept {
  const auto raw = static_cast<std::int32_t>(read_u32_be(p));
  return static_cast<double>(raw) / 65536.0;
}

struct TagSlice {
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;
  bool valid() const noexcept { return data != nullptr && size > 0; }
};

bool parse_xyz_tag(TagSlice tag, double out_xyz[3]) noexcept {
  if (!tag.valid() || tag.size < 20U) {
    return false;
  }
  if (read_u32_be(tag.data) != kSigXyz) {
    return false;
  }
  out_xyz[0] = read_s15_fixed16(tag.data + 8U);
  out_xyz[1] = read_s15_fixed16(tag.data + 12U);
  out_xyz[2] = read_s15_fixed16(tag.data + 16U);
  return std::isfinite(out_xyz[0]) && std::isfinite(out_xyz[1]) && std::isfinite(out_xyz[2]);
}

double eval_safe_pow(double base, double exponent) noexcept {
  if (base <= 0.0) {
    return 0.0;
  }
  if (!std::isfinite(exponent) || exponent <= 0.0) {
    return 0.0;
  }
  const double res = std::pow(base, exponent);
  return std::isfinite(res) ? res : 0.0;
}

bool parse_trc_tag(TagSlice tag, std::array<float, 256>& out_lut) noexcept {
  if (!tag.valid() || tag.size < 12U) {
    return false;
  }
  const std::uint32_t type = read_u32_be(tag.data);
  if (type == kSigCurv) {
    const std::uint32_t count = read_u32_be(tag.data + 8U);
    if (count == 0U) {
      for (std::size_t i = 0; i < 256U; ++i) {
        out_lut[i] = static_cast<float>(i) / 255.0F;
      }
      return true;
    }
    if (count == 1U) {
      if (tag.size < 14U) {
        return false;
      }
      const double gamma = static_cast<double>(read_u16_be(tag.data + 12U)) / 256.0;
      if (gamma <= 0.0 || !std::isfinite(gamma)) {
        return false;
      }
      for (std::size_t i = 0; i < 256U; ++i) {
        const double x = static_cast<double>(i) / 255.0;
        out_lut[i] = static_cast<float>(std::clamp(eval_safe_pow(x, gamma), 0.0, 1.0));
      }
      return true;
    }
    if (count > 65536U) {
      return false;
    }
    const std::size_t required = 12U + static_cast<std::size_t>(count) * 2U;
    if (tag.size < required) {
      return false;
    }
    const double max_idx = static_cast<double>(count - 1U);
    for (std::size_t i = 0; i < 256U; ++i) {
      const double pos = (static_cast<double>(i) / 255.0) * max_idx;
      const auto idx0 = static_cast<std::size_t>(std::floor(pos));
      const std::size_t idx1 = std::min<std::size_t>(idx0 + 1U, static_cast<std::size_t>(count - 1U));
      const double frac = pos - static_cast<double>(idx0);
      const double v0 = static_cast<double>(read_u16_be(tag.data + 12U + idx0 * 2U)) / 65535.0;
      const double v1 = static_cast<double>(read_u16_be(tag.data + 12U + idx1 * 2U)) / 65535.0;
      out_lut[i] = static_cast<float>(std::clamp(v0 + (v1 - v0) * frac, 0.0, 1.0));
    }
    return true;
  }

  if (type == kSigPara) {
    const std::uint16_t func_type = read_u16_be(tag.data + 8U);
    std::size_t param_count = 0U;
    switch (func_type) {
      case 0U:
        param_count = 1U;
        break;
      case 1U:
        param_count = 3U;
        break;
      case 2U:
        param_count = 4U;
        break;
      case 3U:
        param_count = 5U;
        break;
      case 4U:
        param_count = 7U;
        break;
      default:
        return false;
    }
    if (tag.size < 12U + param_count * 4U) {
      return false;
    }
    double p[7] = {};
    for (std::size_t k = 0; k < param_count; ++k) {
      p[k] = read_s15_fixed16(tag.data + 12U + k * 4U);
      if (!std::isfinite(p[k])) {
        return false;
      }
    }
    const double g = p[0];
    const double a = p[1];
    const double b = p[2];
    const double c = p[3];
    const double d = p[4];
    const double e = p[5];
    const double f = p[6];
    if (g <= 0.0) {
      return false;
    }

    for (std::size_t i = 0; i < 256U; ++i) {
      const double x = static_cast<double>(i) / 255.0;
      double y = 0.0;
      switch (func_type) {
        case 0U:
          y = eval_safe_pow(x, g);
          break;
        case 1U: {
          const double threshold = (a != 0.0) ? (-b / a) : 1.0;
          y = (x >= threshold) ? eval_safe_pow(a * x + b, g) : 0.0;
          break;
        }
        case 2U: {
          const double threshold = (a != 0.0) ? (-b / a) : 1.0;
          y = (x >= threshold) ? (eval_safe_pow(a * x + b, g) + c) : c;
          break;
        }
        case 3U:
          y = (x >= d) ? eval_safe_pow(a * x + b, g) : (c * x);
          break;
        case 4U:
          y = (x >= d) ? (eval_safe_pow(a * x + b, g) + e) : (c * x + f);
          break;
        default:
          return false;
      }
      out_lut[i] = static_cast<float>(std::clamp(y, 0.0, 1.0));
    }
    return true;
  }

  return false;
}

void mul_3x3(const double a[3][3], const double b[3][3], double out[3][3]) noexcept {
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) {
      out[row][col] = a[row][0] * b[0][col] + a[row][1] * b[1][col] + a[row][2] * b[2][col];
    }
  }
}

void build_d50_to_linear_srgb_matrix(double out[3][3]) noexcept {
  // 标准 Bradford 视锥响应矩阵（ICC.1-2022 Annex E）。
  static constexpr double kBradford[3][3] = {
      {0.8951000, 0.2664000, -0.1614000},
      {-0.7502000, 1.7135000, 0.0367000},
      {0.0389000, -0.0685000, 1.0296000},
  };
  static constexpr double kD50[3] = {0.9642, 1.0, 0.8249};
  static constexpr double kD65[3] = {0.95047, 1.0, 1.08883};

  double bradford_inv[3][3]{};
  color_math::invert_3x3(kBradford, bradford_inv);

  double cone_d50[3]{};
  double cone_d65[3]{};
  for (int i = 0; i < 3; ++i) {
    cone_d50[i] = kBradford[i][0] * kD50[0] + kBradford[i][1] * kD50[1] + kBradford[i][2] * kD50[2];
    cone_d65[i] = kBradford[i][0] * kD65[0] + kBradford[i][1] * kD65[1] + kBradford[i][2] * kD65[2];
  }

  double scale_diag[3][3] = {};
  for (int i = 0; i < 3; ++i) {
    scale_diag[i][i] = cone_d65[i] / cone_d50[i];
  }

  double tmp[3][3]{};
  double adapt_d50_to_d65[3][3]{};
  mul_3x3(scale_diag, kBradford, tmp);
  mul_3x3(bradford_inv, tmp, adapt_d50_to_d65);

  // 使用同一 D65 白点构造 sRGB 原色 RGB → XYZ_D65 矩阵再求逆，保证 D50 灰阶精确映射到 [1, 1, 1]。
  const color_math::PrimaryXy p = color_math::primary_xy(ColorPrimaries::bt709);
  const double base[3][3] = {
      {p.rx / p.ry, p.gx / p.gy, p.bx / p.by},
      {1.0, 1.0, 1.0},
      {(1.0 - p.rx - p.ry) / p.ry, (1.0 - p.gx - p.gy) / p.gy, (1.0 - p.bx - p.by) / p.by},
  };
  double base_inv[3][3]{};
  color_math::invert_3x3(base, base_inv);
  double s[3]{};
  for (int i = 0; i < 3; ++i) {
    s[i] = base_inv[i][0] * kD65[0] + base_inv[i][1] * kD65[1] + base_inv[i][2] * kD65[2];
  }
  double srgb_to_xyz_d65[3][3]{};
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) {
      srgb_to_xyz_d65[row][col] = base[row][col] * s[col];
    }
  }
  double xyz_d65_to_srgb[3][3]{};
  color_math::invert_3x3(srgb_to_xyz_d65, xyz_d65_to_srgb);

  mul_3x3(xyz_d65_to_srgb, adapt_d50_to_d65, out);
}

}  // namespace

std::optional<IccRgbProfile> parse_rgb_icc_profile(std::span<const std::uint8_t> data) noexcept {
  // ICC 头 128 字节 + 4 字节 tag_count。
  if (data.size() < 132U) {
    return std::nullopt;
  }
  if (read_u32_be(data.data() + 36U) != kSigAcsp) {
    return std::nullopt;
  }
  if (read_u32_be(data.data() + 16U) != kSigRgb) {
    return std::nullopt;
  }
  if (read_u32_be(data.data() + 20U) != kSigXyz) {
    return std::nullopt;
  }

  const std::uint32_t tag_count = read_u32_be(data.data() + 128U);
  if (tag_count == 0U || tag_count > 1024U) {
    return std::nullopt;
  }
  const std::size_t table_end = 132U + static_cast<std::size_t>(tag_count) * 12U;
  if (table_end > data.size()) {
    return std::nullopt;
  }

  TagSlice r_xyz_tag{};
  TagSlice g_xyz_tag{};
  TagSlice b_xyz_tag{};
  TagSlice r_trc_tag{};
  TagSlice g_trc_tag{};
  TagSlice b_trc_tag{};

  for (std::uint32_t i = 0; i < tag_count; ++i) {
    const std::uint8_t* entry = data.data() + 132U + static_cast<std::size_t>(i) * 12U;
    const std::uint32_t sig = read_u32_be(entry);
    const std::uint32_t offset = read_u32_be(entry + 4U);
    const std::uint32_t size = read_u32_be(entry + 8U);
    if (offset > data.size() || size > data.size() - offset) {
      return std::nullopt;
    }
    const TagSlice slice{data.data() + offset, static_cast<std::size_t>(size)};
    switch (sig) {
      case kTagRXYZ:
        r_xyz_tag = slice;
        break;
      case kTagGXYZ:
        g_xyz_tag = slice;
        break;
      case kTagBXYZ:
        b_xyz_tag = slice;
        break;
      case kTagRTRC:
        r_trc_tag = slice;
        break;
      case kTagGTRC:
        g_trc_tag = slice;
        break;
      case kTagBTRC:
        b_trc_tag = slice;
        break;
      default:
        break;
    }
  }

  double r_xyz[3]{};
  double g_xyz[3]{};
  double b_xyz[3]{};
  if (!parse_xyz_tag(r_xyz_tag, r_xyz) || !parse_xyz_tag(g_xyz_tag, g_xyz) ||
      !parse_xyz_tag(b_xyz_tag, b_xyz)) {
    return std::nullopt;
  }
  // 合理性检查：三原色亮度之和应为正（正常接近 1.0）。
  const double sum_y = r_xyz[1] + g_xyz[1] + b_xyz[1];
  if (!(sum_y > 0.1 && sum_y < 10.0)) {
    return std::nullopt;
  }

  IccRgbProfile profile;
  if (!parse_trc_tag(r_trc_tag, profile.r_lut) || !parse_trc_tag(g_trc_tag, profile.g_lut) ||
      !parse_trc_tag(b_trc_tag, profile.b_lut)) {
    return std::nullopt;
  }

  const double rgb_to_xyz_d50[3][3] = {
      {r_xyz[0], g_xyz[0], b_xyz[0]},
      {r_xyz[1], g_xyz[1], b_xyz[1]},
      {r_xyz[2], g_xyz[2], b_xyz[2]},
  };

  double d50_to_srgb[3][3]{};
  build_d50_to_linear_srgb_matrix(d50_to_srgb);

  double combined[3][3]{};
  mul_3x3(d50_to_srgb, rgb_to_xyz_d50, combined);
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) {
      if (!std::isfinite(combined[row][col])) {
        return std::nullopt;
      }
      profile.rgb_to_linear_srgb[row][col] = static_cast<float>(combined[row][col]);
    }
  }
  profile.valid = true;
  return profile;
}

bool is_effectively_srgb(const IccRgbProfile& profile) noexcept {
  if (!profile.valid) {
    return false;
  }
  constexpr float kMatrixEps = 0.015F;
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) {
      const float expected = (row == col) ? 1.0F : 0.0F;
      if (std::fabs(profile.rgb_to_linear_srgb[row][col] - expected) > kMatrixEps) {
        return false;
      }
    }
  }
  constexpr float kTrcEps = 0.015F;
  const auto& srgb_lut = color_math::transfer_luts().u8_to_linear_srgb;
  for (std::size_t i = 0; i < 256U; ++i) {
    if (std::fabs(profile.r_lut[i] - srgb_lut[i]) > kTrcEps ||
        std::fabs(profile.g_lut[i] - srgb_lut[i]) > kTrcEps ||
        std::fabs(profile.b_lut[i] - srgb_lut[i]) > kTrcEps) {
      return false;
    }
  }
  return true;
}

void apply_icc_to_bgra8(std::uint8_t* bgra, std::size_t pixel_count, const IccRgbProfile& profile,
                        bool preserve_straight_alpha) noexcept {
  if (bgra == nullptr || pixel_count == 0U || !profile.valid) {
    return;
  }
  const auto& lin_to_u8 = color_math::transfer_luts().linear_to_u8_srgb;
  const float m00 = profile.rgb_to_linear_srgb[0][0];
  const float m01 = profile.rgb_to_linear_srgb[0][1];
  const float m02 = profile.rgb_to_linear_srgb[0][2];
  const float m10 = profile.rgb_to_linear_srgb[1][0];
  const float m11 = profile.rgb_to_linear_srgb[1][1];
  const float m12 = profile.rgb_to_linear_srgb[1][2];
  const float m20 = profile.rgb_to_linear_srgb[2][0];
  const float m21 = profile.rgb_to_linear_srgb[2][1];
  const float m22 = profile.rgb_to_linear_srgb[2][2];

  for (std::size_t i = 0; i < pixel_count; ++i) {
    std::uint8_t* px = bgra + i * 4U;
    std::uint8_t b8 = px[0];
    std::uint8_t g8 = px[1];
    std::uint8_t r8 = px[2];
    const std::uint8_t a8 = px[3];

    if (!preserve_straight_alpha) {
      if (a8 == 0U) {
        continue;
      }
      if (a8 < 255U) {
        b8 = static_cast<std::uint8_t>(std::min<unsigned>(255U, (b8 * 255U + a8 / 2U) / a8));
        g8 = static_cast<std::uint8_t>(std::min<unsigned>(255U, (g8 * 255U + a8 / 2U) / a8));
        r8 = static_cast<std::uint8_t>(std::min<unsigned>(255U, (r8 * 255U + a8 / 2U) / a8));
      }
    }

    const float lr = profile.r_lut[r8];
    const float lg = profile.g_lut[g8];
    const float lb = profile.b_lut[b8];

    const float out_r = m00 * lr + m01 * lg + m02 * lb;
    const float out_g = m10 * lr + m11 * lg + m12 * lb;
    const float out_b = m20 * lr + m21 * lg + m22 * lb;

    const auto clipped = color_math::gamut_clip_preserve_luma_bt709(out_r, out_g, out_b);

    std::uint8_t dst_r = lin_to_u8[static_cast<std::size_t>(std::lround(clipped[0] * 4095.0F))];
    std::uint8_t dst_g = lin_to_u8[static_cast<std::size_t>(std::lround(clipped[1] * 4095.0F))];
    std::uint8_t dst_b = lin_to_u8[static_cast<std::size_t>(std::lround(clipped[2] * 4095.0F))];

    if (!preserve_straight_alpha && a8 < 255U) {
      dst_b = static_cast<std::uint8_t>((static_cast<unsigned>(dst_b) * a8 + 127U) / 255U);
      dst_g = static_cast<std::uint8_t>((static_cast<unsigned>(dst_g) * a8 + 127U) / 255U);
      dst_r = static_cast<std::uint8_t>((static_cast<unsigned>(dst_r) * a8 + 127U) / 255U);
    }

    px[0] = dst_b;
    px[1] = dst_g;
    px[2] = dst_r;
    px[3] = a8;
  }
}

}  // namespace yacut::core::icc
