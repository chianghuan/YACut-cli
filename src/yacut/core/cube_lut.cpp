// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/cube_lut.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "yacut/core/color_math.hpp"

namespace yacut::core {
namespace {

void fnv1a_update(std::uint64_t& h, const void* data, std::size_t bytes) noexcept {
  const auto* p = static_cast<const std::uint8_t*>(data);
  for (std::size_t i = 0; i < bytes; ++i) {
    h ^= static_cast<std::uint64_t>(p[i]);
    h *= 1099511628211ULL;
  }
}

std::string_view trim_ws(std::string_view s) noexcept {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

}  // namespace

void BakedColorLut3D::compute_hash() noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  fnv1a_update(h, &edge_size, sizeof(edge_size));
  const auto shaper_u8 = static_cast<std::uint8_t>(shaper);
  fnv1a_update(h, &shaper_u8, sizeof(shaper_u8));
  fnv1a_update(h, domain_min.data(), sizeof(float) * domain_min.size());
  fnv1a_update(h, domain_max.data(), sizeof(float) * domain_max.size());
  if (!rgba.empty()) {
    fnv1a_update(h, rgba.data(), rgba.size() * sizeof(float));
  }
  hash = (h == 0ULL) ? 1ULL : h;
}

std::array<float, 3> BakedColorLut3D::evaluate(float r, float g, float b) const noexcept {
  if (!valid()) {
    return {r, g, b};
  }
  float u = r;
  float v = g;
  float w = b;
  if (shaper == ColorShaperMode::acescct) {
    u = color_math::acescct_encode(u);
    v = color_math::acescct_encode(v);
    w = color_math::acescct_encode(w);
  } else {
    const float span_r = std::max(domain_max[0] - domain_min[0], 1e-6F);
    const float span_g = std::max(domain_max[1] - domain_min[1], 1e-6F);
    const float span_b = std::max(domain_max[2] - domain_min[2], 1e-6F);
    u = (u - domain_min[0]) / span_r;
    v = (v - domain_min[1]) / span_g;
    w = (w - domain_min[2]) / span_b;
  }
  u = std::clamp(u, 0.0F, 1.0F);
  v = std::clamp(v, 0.0F, 1.0F);
  w = std::clamp(w, 0.0F, 1.0F);

  const std::uint32_t n = edge_size;
  const float scale = static_cast<float>(n - 1U);
  const float fx = u * scale;
  const float fy = v * scale;
  const float fz = w * scale;

  const std::uint32_t x0 = std::min(static_cast<std::uint32_t>(fx), n - 1U);
  const std::uint32_t y0 = std::min(static_cast<std::uint32_t>(fy), n - 1U);
  const std::uint32_t z0 = std::min(static_cast<std::uint32_t>(fz), n - 1U);
  const std::uint32_t x1 = std::min(x0 + 1U, n - 1U);
  const std::uint32_t y1 = std::min(y0 + 1U, n - 1U);
  const std::uint32_t z1 = std::min(z0 + 1U, n - 1U);

  const float tx = fx - static_cast<float>(x0);
  const float ty = fy - static_cast<float>(y0);
  const float tz = fz - static_cast<float>(z0);

  auto fetch = [&](std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept -> const float* {
    const std::size_t idx =
        ((static_cast<std::size_t>(z) * n + static_cast<std::size_t>(y)) * n +
         static_cast<std::size_t>(x)) *
        4U;
    return &rgba[idx];
  };

  const float* c000 = fetch(x0, y0, z0);
  const float* c100 = fetch(x1, y0, z0);
  const float* c010 = fetch(x0, y1, z0);
  const float* c110 = fetch(x1, y1, z0);
  const float* c001 = fetch(x0, y0, z1);
  const float* c101 = fetch(x1, y0, z1);
  const float* c011 = fetch(x0, y1, z1);
  const float* c111 = fetch(x1, y1, z1);

  std::array<float, 3> out{};
  for (int ch = 0; ch < 3; ++ch) {
    const float c00 = c000[ch] + (c100[ch] - c000[ch]) * tx;
    const float c10 = c010[ch] + (c110[ch] - c010[ch]) * tx;
    const float c01 = c001[ch] + (c101[ch] - c001[ch]) * tx;
    const float c11 = c011[ch] + (c111[ch] - c011[ch]) * tx;
    const float c0 = c00 + (c10 - c00) * ty;
    const float c1 = c01 + (c11 - c01) * ty;
    out[static_cast<std::size_t>(ch)] = c0 + (c1 - c0) * tz;
  }
  return out;
}

Expected<BakedColorLut3D> parse_cube_lut_text(std::string_view text) {
  BakedColorLut3D lut;
  lut.shaper = ColorShaperMode::none;

  std::size_t pos = 0;
  std::size_t data_entries = 0;
  std::size_t expected_entries = 0;

  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view raw_line =
        (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? text.size() : (nl + 1U);

    const std::string_view line = trim_ws(raw_line);
    if (line.empty() || line.front() == '#') {
      continue;
    }

    if (line.rfind("TITLE", 0) == 0) {
      std::string_view rest = trim_ws(line.substr(5));
      if (rest.size() >= 2U && rest.front() == '"' && rest.back() == '"') {
        rest = rest.substr(1, rest.size() - 2U);
      }
      lut.description = std::string(rest);
      continue;
    }
    if (line.rfind("LUT_1D_SIZE", 0) == 0) {
      return ErrorCode::unsupported_format;
    }
    if (line.rfind("LUT_3D_SIZE", 0) == 0) {
      std::istringstream iss{std::string(line.substr(11))};
      std::uint32_t sz = 0;
      if (!(iss >> sz) || sz < 2U || sz > 129U) {
        return ErrorCode::invalid_argument;
      }
      lut.edge_size = sz;
      expected_entries = static_cast<std::size_t>(sz) * sz * sz;
      lut.rgba.clear();
      lut.rgba.reserve(expected_entries * 4U);
      continue;
    }
    if (line.rfind("DOMAIN_MIN", 0) == 0) {
      std::istringstream iss{std::string(line.substr(10))};
      if (!(iss >> lut.domain_min[0] >> lut.domain_min[1] >> lut.domain_min[2])) {
        return ErrorCode::invalid_argument;
      }
      continue;
    }
    if (line.rfind("DOMAIN_MAX", 0) == 0) {
      std::istringstream iss{std::string(line.substr(10))};
      if (!(iss >> lut.domain_max[0] >> lut.domain_max[1] >> lut.domain_max[2])) {
        return ErrorCode::invalid_argument;
      }
      continue;
    }

    // 跳过未知的非数字元信息关键字；数字行解析为 R G B 三元组。
    const char first = line.front();
    if (!((first >= '0' && first <= '9') || first == '-' || first == '+' || first == '.')) {
      continue;
    }
    if (lut.edge_size < 2U) {
      return ErrorCode::invalid_argument;
    }
    std::istringstream iss{std::string(line)};
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
    if (!(iss >> r >> g >> b) || !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
      return ErrorCode::invalid_argument;
    }
    if (data_entries >= expected_entries) {
      return ErrorCode::invalid_argument;
    }
    lut.rgba.push_back(r);
    lut.rgba.push_back(g);
    lut.rgba.push_back(b);
    lut.rgba.push_back(1.0F);
    ++data_entries;
  }

  if (expected_entries == 0U || data_entries != expected_entries || !lut.valid()) {
    return ErrorCode::invalid_argument;
  }
  lut.compute_hash();
  return lut;
}

Expected<BakedColorLut3D> load_cube_lut_file(std::string_view path) {
  if (path.empty()) {
    return ErrorCode::invalid_argument;
  }
  std::ifstream ifs(std::string(path), std::ios::binary);
  if (!ifs.is_open()) {
    return ErrorCode::container_open_failed;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (ifs.bad()) {
    return ErrorCode::container_read_failed;
  }
  return parse_cube_lut_text(oss.str());
}

BakedColorLut3D bake_idt_cube_lut(const BakedColorLut3D& raw_lut,
                                  TransferFunction output_transfer,
                                  ColorPrimaries output_primaries,
                                  ColorPrimaries working_primaries) {
  BakedColorLut3D out = raw_lut;
  if (!out.valid()) {
    return out;
  }

  const TransferFunction eff_tf =
      (output_transfer == TransferFunction::unspecified) ? TransferFunction::sdr
                                                         : output_transfer;
  const ColorPrimaries eff_src_p =
      (output_primaries == ColorPrimaries::unspecified) ? ColorPrimaries::bt709
                                                        : output_primaries;
  const ColorPrimaries eff_dst_p =
      (working_primaries == ColorPrimaries::unspecified) ? ColorPrimaries::bt709
                                                         : working_primaries;

  const std::uint32_t tf_code = color_math::transfer_code(eff_tf);
  const bool need_eotf = (tf_code != color_math::kTransferLinear);
  const bool need_gamut = (eff_src_p != eff_dst_p);
  if (!need_eotf && !need_gamut) {
    out.compute_hash();
    return out;
  }

  const color_math::Mat3 mat = need_gamut ? color_math::gamut_matrix(eff_src_p, eff_dst_p)
                                          : color_math::Mat3{};
  const std::size_t voxel_count = out.rgba.size() / 4U;
  for (std::size_t i = 0; i < voxel_count; ++i) {
    float r = out.rgba[i * 4U + 0U];
    float g = out.rgba[i * 4U + 1U];
    float b = out.rgba[i * 4U + 2U];
    if (need_eotf) {
      r = color_math::to_linear(r, tf_code);
      g = color_math::to_linear(g, tf_code);
      b = color_math::to_linear(b, tf_code);
    }
    if (need_gamut) {
      const float nr = mat.m[0][0] * r + mat.m[0][1] * g + mat.m[0][2] * b;
      const float ng = mat.m[1][0] * r + mat.m[1][1] * g + mat.m[1][2] * b;
      const float nb = mat.m[2][0] * r + mat.m[2][1] * g + mat.m[2][2] * b;
      r = nr;
      g = ng;
      b = nb;
    }
    out.rgba[i * 4U + 0U] = r;
    out.rgba[i * 4U + 1U] = g;
    out.rgba[i * 4U + 2U] = b;
  }
  out.description += " [idt->linear]";
  out.compute_hash();
  return out;
}

std::optional<LookLutSpace> parse_look_lut_space(std::string_view name) noexcept {
  if (name == "srgb") {
    return LookLutSpace::srgb;
  }
  if (name == "bt709") {
    return LookLutSpace::bt709;
  }
  if (name == "acescct") {
    return LookLutSpace::acescct;
  }
  if (name == "linear") {
    return LookLutSpace::linear;
  }
  return std::nullopt;
}

std::string_view look_lut_space_name(LookLutSpace space) noexcept {
  switch (space) {
    case LookLutSpace::srgb:
      return "srgb";
    case LookLutSpace::bt709:
      return "bt709";
    case LookLutSpace::acescct:
      return "acescct";
    case LookLutSpace::linear:
      return "linear";
  }
  return "srgb";
}

BakedColorLut3D bake_look_cube_lut(const BakedColorLut3D& raw_lut, LookLutSpace input_space,
                                   ColorPrimaries working_primaries) {
  BakedColorLut3D out = raw_lut;
  if (!out.valid()) {
    return out;
  }

  out.shaper =
      (input_space == LookLutSpace::acescct) ? ColorShaperMode::acescct : ColorShaperMode::none;

  const std::size_t voxel_count = out.rgba.size() / 4U;
  if (input_space == LookLutSpace::srgb) {
    for (std::size_t i = 0; i < voxel_count; ++i) {
      out.rgba[i * 4U + 0U] = color_math::srgb_to_linear(out.rgba[i * 4U + 0U]);
      out.rgba[i * 4U + 1U] = color_math::srgb_to_linear(out.rgba[i * 4U + 1U]);
      out.rgba[i * 4U + 2U] = color_math::srgb_to_linear(out.rgba[i * 4U + 2U]);
    }
  } else if (input_space == LookLutSpace::bt709) {
    for (std::size_t i = 0; i < voxel_count; ++i) {
      out.rgba[i * 4U + 0U] = color_math::bt709_to_linear(out.rgba[i * 4U + 0U]);
      out.rgba[i * 4U + 1U] = color_math::bt709_to_linear(out.rgba[i * 4U + 1U]);
      out.rgba[i * 4U + 2U] = color_math::bt709_to_linear(out.rgba[i * 4U + 2U]);
    }
  } else if (input_space == LookLutSpace::acescct) {
    for (std::size_t i = 0; i < voxel_count; ++i) {
      for (std::size_t ch = 0; ch < 3U; ++ch) {
        const float v = std::min(out.rgba[i * 4U + ch], 1.05F);
        out.rgba[i * 4U + ch] = std::max(color_math::acescct_decode(v), 0.0F);
      }
    }
  }
  // LookLutSpace::linear: 输出体素已是线性工作空间值，原样保留（含 HDR > 1.0）。

  (void)working_primaries;
  out.description += " [look:";
  out.description += look_lut_space_name(input_space);
  out.description += "->linear]";
  out.compute_hash();
  return out;
}

std::array<float, 3> evaluate_look_lut(const BakedColorLut3D& baked_lut, LookLutSpace input_space,
                                       float r, float g, float b) noexcept {
  if (!baked_lut.valid()) {
    return {r, g, b};
  }
  float enc_r = r;
  float enc_g = g;
  float enc_b = b;
  switch (input_space) {
    case LookLutSpace::srgb:
      enc_r = color_math::linear_to_srgb(r);
      enc_g = color_math::linear_to_srgb(g);
      enc_b = color_math::linear_to_srgb(b);
      break;
    case LookLutSpace::bt709:
      enc_r = color_math::linear_to_bt709(r);
      enc_g = color_math::linear_to_bt709(g);
      enc_b = color_math::linear_to_bt709(b);
      break;
    case LookLutSpace::acescct:
      enc_r = color_math::acescct_encode(std::max(r, 0.0F));
      enc_g = color_math::acescct_encode(std::max(g, 0.0F));
      enc_b = color_math::acescct_encode(std::max(b, 0.0F));
      break;
    case LookLutSpace::linear:
      break;
  }

  const float span_r = std::max(baked_lut.domain_max[0] - baked_lut.domain_min[0], 1e-6F);
  const float span_g = std::max(baked_lut.domain_max[1] - baked_lut.domain_min[1], 1e-6F);
  const float span_b = std::max(baked_lut.domain_max[2] - baked_lut.domain_min[2], 1e-6F);
  const float u = std::clamp((enc_r - baked_lut.domain_min[0]) / span_r, 0.0F, 1.0F);
  const float v = std::clamp((enc_g - baked_lut.domain_min[1]) / span_g, 0.0F, 1.0F);
  const float w = std::clamp((enc_b - baked_lut.domain_min[2]) / span_b, 0.0F, 1.0F);

  const std::uint32_t n = baked_lut.edge_size;
  const float scale = static_cast<float>(n - 1U);
  const float fx = u * scale;
  const float fy = v * scale;
  const float fz = w * scale;

  const std::uint32_t x0 = std::min(static_cast<std::uint32_t>(fx), n - 1U);
  const std::uint32_t y0 = std::min(static_cast<std::uint32_t>(fy), n - 1U);
  const std::uint32_t z0 = std::min(static_cast<std::uint32_t>(fz), n - 1U);
  const std::uint32_t x1 = std::min(x0 + 1U, n - 1U);
  const std::uint32_t y1 = std::min(y0 + 1U, n - 1U);
  const std::uint32_t z1 = std::min(z0 + 1U, n - 1U);

  const float tx = fx - static_cast<float>(x0);
  const float ty = fy - static_cast<float>(y0);
  const float tz = fz - static_cast<float>(z0);

  auto fetch = [&](std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept -> const float* {
    const std::size_t idx =
        ((static_cast<std::size_t>(z) * n + static_cast<std::size_t>(y)) * n +
         static_cast<std::size_t>(x)) *
        4U;
    return &baked_lut.rgba[idx];
  };

  const float* c000 = fetch(x0, y0, z0);
  const float* c100 = fetch(x1, y0, z0);
  const float* c010 = fetch(x0, y1, z0);
  const float* c110 = fetch(x1, y1, z0);
  const float* c001 = fetch(x0, y0, z1);
  const float* c101 = fetch(x1, y0, z1);
  const float* c011 = fetch(x0, y1, z1);
  const float* c111 = fetch(x1, y1, z1);

  std::array<float, 3> out{};
  for (int ch = 0; ch < 3; ++ch) {
    const float c00 = c000[ch] + (c100[ch] - c000[ch]) * tx;
    const float c10 = c010[ch] + (c110[ch] - c010[ch]) * tx;
    const float c01 = c001[ch] + (c101[ch] - c001[ch]) * tx;
    const float c11 = c011[ch] + (c111[ch] - c011[ch]) * tx;
    const float c0 = c00 + (c10 - c00) * ty;
    const float c1 = c01 + (c11 - c01) * ty;
    out[static_cast<std::size_t>(ch)] = c0 + (c1 - c0) * tz;
  }
  return out;
}

}  // namespace yacut::core
