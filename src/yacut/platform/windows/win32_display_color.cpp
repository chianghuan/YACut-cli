// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/platform/windows/win32_display_color.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <icm.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <vector>

#include "yacut/platform/windows/win32_com.hpp"

namespace yacut::platform::windows {
namespace {

struct Mat3 {
  double m[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
};

struct Vec3 {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
};

Mat3 mul_mat3(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r{};
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    }
  }
  return r;
}

Vec3 mul_mat3_vec(const Mat3& a, Vec3 v) noexcept {
  return Vec3{
      a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z,
      a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
      a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z,
  };
}

bool invert_mat3(const Mat3& a, Mat3& out) noexcept {
  const double c00 = a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1];
  const double c01 = -(a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]);
  const double c02 = a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0];
  const double c10 = -(a.m[0][1] * a.m[2][2] - a.m[0][2] * a.m[2][1]);
  const double c11 = a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0];
  const double c12 = -(a.m[0][0] * a.m[2][1] - a.m[0][1] * a.m[2][0]);
  const double c20 = a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1];
  const double c21 = -(a.m[0][0] * a.m[1][2] - a.m[0][2] * a.m[1][0]);
  const double c22 = a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0];
  const double det = a.m[0][0] * c00 + a.m[0][1] * c01 + a.m[0][2] * c02;
  if (std::abs(det) < 1e-8) {
    return false;
  }
  const double inv = 1.0 / det;
  out.m[0][0] = c00 * inv;
  out.m[0][1] = c10 * inv;
  out.m[0][2] = c20 * inv;
  out.m[1][0] = c01 * inv;
  out.m[1][1] = c11 * inv;
  out.m[1][2] = c21 * inv;
  out.m[2][0] = c02 * inv;
  out.m[2][1] = c12 * inv;
  out.m[2][2] = c22 * inv;
  return true;
}

Vec3 xy_to_xyz(double x, double y) noexcept {
  return Vec3{x / y, 1.0, (1.0 - x - y) / y};
}

Mat3 bradford_adaptation(Vec3 src_white, Vec3 dst_white) noexcept {
  constexpr Mat3 kBradford{{{0.8951000, 0.2664000, -0.1614000},
                            {-0.7502000, 1.7135000, 0.0367000},
                            {0.0389000, -0.0685000, 1.0296000}}};
  Mat3 inv_bradford{};
  if (!invert_mat3(kBradford, inv_bradford)) {
    return Mat3{};
  }
  const Vec3 src_cone = mul_mat3_vec(kBradford, src_white);
  const Vec3 dst_cone = mul_mat3_vec(kBradford, dst_white);
  if (std::abs(src_cone.x) < 1e-8 || std::abs(src_cone.y) < 1e-8 || std::abs(src_cone.z) < 1e-8) {
    return Mat3{};
  }
  Mat3 scale{};
  scale.m[0][0] = dst_cone.x / src_cone.x;
  scale.m[1][1] = dst_cone.y / src_cone.y;
  scale.m[2][2] = dst_cone.z / src_cone.z;
  return mul_mat3(inv_bradford, mul_mat3(scale, kBradford));
}

bool rgb_to_xyz_from_xy(double rx, double ry, double gx, double gy, double bx, double by,
                        Vec3 white, Mat3& out) noexcept {
  if (ry <= 0.05 || gy <= 0.05 || by <= 0.005 || white.y <= 0.05) {
    return false;
  }
  Mat3 basis{};
  const Vec3 r = xy_to_xyz(rx, ry);
  const Vec3 g = xy_to_xyz(gx, gy);
  const Vec3 b = xy_to_xyz(bx, by);
  basis.m[0][0] = r.x;
  basis.m[1][0] = r.y;
  basis.m[2][0] = r.z;
  basis.m[0][1] = g.x;
  basis.m[1][1] = g.y;
  basis.m[2][1] = g.z;
  basis.m[0][2] = b.x;
  basis.m[1][2] = b.y;
  basis.m[2][2] = b.z;

  Mat3 inv_b{};
  if (!invert_mat3(basis, inv_b)) {
    return false;
  }
  const Vec3 s = mul_mat3_vec(inv_b, white);
  if (s.x <= 0.0 || s.y <= 0.0 || s.z <= 0.0) {
    return false;
  }
  for (int row = 0; row < 3; ++row) {
    out.m[row][0] = basis.m[row][0] * s.x;
    out.m[row][1] = basis.m[row][1] * s.y;
    out.m[row][2] = basis.m[row][2] * s.z;
  }
  return true;
}

DisplayColorMatrix3x3 finalize_matrix(const Mat3& m) noexcept {
  // 若与单位阵偏差极小（标准 sRGB 显示器），直接关闭矩阵跳过多余计算。
  double max_diff = 0.0;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      const double expected = (i == j) ? 1.0 : 0.0;
      const double diff = std::abs(m.m[i][j] - expected);
      if (diff > max_diff) {
        max_diff = diff;
      }
      if (!std::isfinite(m.m[i][j]) || std::abs(m.m[i][j]) > 4.0) {
        return DisplayColorMatrix3x3{};
      }
    }
  }
  if (max_diff < 0.015) {
    return DisplayColorMatrix3x3{};
  }
  DisplayColorMatrix3x3 out{};
  out.enabled = true;
  for (int j = 0; j < 3; ++j) {
    out.row0[static_cast<std::size_t>(j)] = static_cast<float>(m.m[0][j]);
    out.row1[static_cast<std::size_t>(j)] = static_cast<float>(m.m[1][j]);
    out.row2[static_cast<std::size_t>(j)] = static_cast<float>(m.m[2][j]);
  }
  return out;
}

std::uint32_t read_be_u32(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24U) | (static_cast<std::uint32_t>(p[1]) << 16U) |
         (static_cast<std::uint32_t>(p[2]) << 8U) | static_cast<std::uint32_t>(p[3]);
}

double read_s15fixed16(const std::uint8_t* p) noexcept {
  const auto raw = static_cast<std::int32_t>(read_be_u32(p));
  return static_cast<double>(raw) / 65536.0;
}

bool is_monitor_advanced_color_enabled(const wchar_t* gdi_device_name) noexcept try {
  std::uint32_t path_count = 0;
  std::uint32_t mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
          ERROR_SUCCESS ||
      path_count == 0) {
    return false;
  }
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                         modes.data(), nullptr) != ERROR_SUCCESS) {
    return false;
  }

  for (std::uint32_t i = 0; i < path_count; ++i) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
    src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src_name.header.size = sizeof(src_name);
    src_name.header.adapterId = paths[i].sourceInfo.adapterId;
    src_name.header.id = paths[i].sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) {
      continue;
    }
    if (std::wcscmp(src_name.viewGdiDeviceName, gdi_device_name) != 0) {
      continue;
    }

    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color_info{};
    color_info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    color_info.header.size = sizeof(color_info);
    color_info.header.adapterId = paths[i].targetInfo.adapterId;
    color_info.header.id = paths[i].targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&color_info.header) == ERROR_SUCCESS) {
      return color_info.advancedColorEnabled != 0;
    }
  }
  return false;
} catch (...) {
  return false;
}

bool query_dxgi_output_primaries(HMONITOR monitor, DisplayColorMatrix3x3& out) noexcept {
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4),
                                reinterpret_cast<void**>(factory.put()))) ||
      !factory) {
    return false;
  }
  for (UINT ai = 0;; ++ai) {
    ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(ai, adapter.put()) == DXGI_ERROR_NOT_FOUND || !adapter) {
      break;
    }
    for (UINT oi = 0;; ++oi) {
      ComPtr<IDXGIOutput> output;
      if (adapter->EnumOutputs(oi, output.put()) == DXGI_ERROR_NOT_FOUND || !output) {
        break;
      }
      ComPtr<IDXGIOutput6> output6;
      if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                           reinterpret_cast<void**>(output6.put()))) &&
          output6) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output6->GetDesc1(&desc1)) && desc1.Monitor == monitor) {
          out = compute_display_color_from_primaries(
              desc1.RedPrimary[0], desc1.RedPrimary[1], desc1.GreenPrimary[0],
              desc1.GreenPrimary[1], desc1.BluePrimary[0], desc1.BluePrimary[1],
              desc1.WhitePoint[0], desc1.WhitePoint[1]);
          return true;
        }
      }
    }
  }
  return false;
}

std::uint64_t next_lut_generation() noexcept {
  static std::atomic<std::uint64_t> counter{0};
  return counter.fetch_add(1, std::memory_order_relaxed) + 1U;
}

double srgb_to_linear_ch(double v) noexcept {
  return (v <= 0.04045) ? (v / 12.92) : std::pow((v + 0.055) / 1.055, 2.4);
}

double linear_to_srgb_ch(double v) noexcept {
  const double c = std::clamp(v, 0.0, 1.0);
  return (c <= 0.0031308) ? (c * 12.92) : (1.055 * std::pow(c, 1.0 / 2.4) - 0.055);
}

std::uint16_t float_to_u16(double v) noexcept {
  const double clamped = std::clamp(v, 0.0, 1.0);
  return static_cast<std::uint16_t>(std::llround(clamped * 65535.0));
}

}  // namespace

DisplayColorMatrix3x3 compute_display_color_from_icc(const std::uint8_t* icc_data,
                                                     std::size_t icc_size) noexcept {
  if (icc_data == nullptr || icc_size < 132) {
    return DisplayColorMatrix3x3{};
  }
  // 校验 ICC 头魔数 'acsp'（偏移 36）。
  if (std::memcmp(icc_data + 36, "acsp", 4) != 0) {
    return DisplayColorMatrix3x3{};
  }
  // 仅处理 RGB 色彩空间（偏移 16 == 'RGB '）。
  if (std::memcmp(icc_data + 16, "RGB ", 4) != 0) {
    return DisplayColorMatrix3x3{};
  }

  const std::uint32_t tag_count = read_be_u32(icc_data + 128);
  if (tag_count == 0 || tag_count > 256 ||
      132U + static_cast<std::size_t>(tag_count) * 12U > icc_size) {
    return DisplayColorMatrix3x3{};
  }

  bool has_r = false;
  bool has_g = false;
  bool has_b = false;
  Vec3 r_xyz{};
  Vec3 g_xyz{};
  Vec3 b_xyz{};

  for (std::uint32_t i = 0; i < tag_count; ++i) {
    const std::uint8_t* entry = icc_data + 132U + static_cast<std::size_t>(i) * 12U;
    const std::uint32_t offset = read_be_u32(entry + 4);
    const std::uint32_t size = read_be_u32(entry + 8);
    if (size < 20 || static_cast<std::size_t>(offset) + size > icc_size) {
      continue;
    }
    const std::uint8_t* tag = icc_data + offset;
    if (std::memcmp(tag, "XYZ ", 4) != 0) {
      continue;
    }
    const Vec3 xyz{read_s15fixed16(tag + 8), read_s15fixed16(tag + 12), read_s15fixed16(tag + 16)};
    if (std::memcmp(entry, "rXYZ", 4) == 0) {
      r_xyz = xyz;
      has_r = true;
    } else if (std::memcmp(entry, "gXYZ", 4) == 0) {
      g_xyz = xyz;
      has_g = true;
    } else if (std::memcmp(entry, "bXYZ", 4) == 0) {
      b_xyz = xyz;
      has_b = true;
    }
  }

  if (!has_r || !has_g || !has_b) {
    return DisplayColorMatrix3x3{};
  }

  // 检验 D50 PCS 白点加和合理性（避免异常/LUT-only 占位矩阵）。
  const double sum_x = r_xyz.x + g_xyz.x + b_xyz.x;
  const double sum_y = r_xyz.y + g_xyz.y + b_xyz.y;
  const double sum_z = r_xyz.z + g_xyz.z + b_xyz.z;
  if (sum_x < 0.7 || sum_x > 1.3 || sum_y < 0.8 || sum_y > 1.2 || sum_z < 0.5 || sum_z > 1.2) {
    return DisplayColorMatrix3x3{};
  }

  Mat3 display_to_d50{};
  display_to_d50.m[0][0] = r_xyz.x;
  display_to_d50.m[1][0] = r_xyz.y;
  display_to_d50.m[2][0] = r_xyz.z;
  display_to_d50.m[0][1] = g_xyz.x;
  display_to_d50.m[1][1] = g_xyz.y;
  display_to_d50.m[2][1] = g_xyz.z;
  display_to_d50.m[0][2] = b_xyz.x;
  display_to_d50.m[1][2] = b_xyz.y;
  display_to_d50.m[2][2] = b_xyz.z;

  Mat3 inv_display{};
  if (!invert_mat3(display_to_d50, inv_display)) {
    return DisplayColorMatrix3x3{};
  }

  // 计算标准 sRGB(D65) 经 Bradford 色适应到 ICC PCS D50 的矩阵。
  const Vec3 d65 = xy_to_xyz(0.3127, 0.3290);
  const Vec3 d50{0.9642, 1.0000, 0.8249};
  Mat3 srgb_d65{};
  if (!rgb_to_xyz_from_xy(0.640, 0.330, 0.300, 0.600, 0.150, 0.060, d65, srgb_d65)) {
    return DisplayColorMatrix3x3{};
  }
  const Mat3 srgb_d50 = mul_mat3(bradford_adaptation(d65, d50), srgb_d65);
  const Mat3 srgb_to_display = mul_mat3(inv_display, srgb_d50);
  return finalize_matrix(srgb_to_display);
}

DisplayColorMatrix3x3 compute_display_color_from_primaries(double rx, double ry, double gx,
                                                           double gy, double bx, double by,
                                                           double wx, double wy) noexcept {
  if (wy <= 0.05) {
    return DisplayColorMatrix3x3{};
  }
  const Vec3 d65 = xy_to_xyz(0.3127, 0.3290);
  const Vec3 dst_white = xy_to_xyz(wx, wy);

  Mat3 srgb_d65{};
  Mat3 display_xyz{};
  if (!rgb_to_xyz_from_xy(0.640, 0.330, 0.300, 0.600, 0.150, 0.060, d65, srgb_d65) ||
      !rgb_to_xyz_from_xy(rx, ry, gx, gy, bx, by, dst_white, display_xyz)) {
    return DisplayColorMatrix3x3{};
  }
  Mat3 inv_display{};
  if (!invert_mat3(display_xyz, inv_display)) {
    return DisplayColorMatrix3x3{};
  }
  const Mat3 adapt = bradford_adaptation(d65, dst_white);
  const Mat3 srgb_to_display = mul_mat3(inv_display, mul_mat3(adapt, srgb_d65));
  return finalize_matrix(srgb_to_display);
}

DisplayColorLut3D bake_display_lut3d_from_icc(const std::uint8_t* icc_data, std::size_t icc_size,
                                              std::uint32_t size) noexcept try {
  if (icc_data == nullptr || icc_size < 132 || size < 2 || size > 65) {
    return DisplayColorLut3D{};
  }
  if (std::memcmp(icc_data + 36, "acsp", 4) != 0 || std::memcmp(icc_data + 16, "RGB ", 4) != 0) {
    return DisplayColorLut3D{};
  }

  // 1. 打开系统标准 sRGB Profile 作为源空间。
  // MinGW wingdi.h 将 LCS_sRGB 定义为多字符常量 'sRGB'，在 -Werror=multichar 下会报错，
  // 这里用等价的 FourCC 常量值 0x73524742。
  constexpr DWORD kLcsSrgb = (static_cast<DWORD>('s') << 24) | (static_cast<DWORD>('R') << 16) |
                             (static_cast<DWORD>('G') << 8) | static_cast<DWORD>('B');
  DWORD srgb_len = 0;
  GetStandardColorSpaceProfileW(nullptr, kLcsSrgb, nullptr, &srgb_len);
  if (srgb_len < sizeof(wchar_t) || srgb_len > 8192) {
    return DisplayColorLut3D{};
  }
  std::vector<wchar_t> srgb_path(srgb_len / sizeof(wchar_t) + 1, L'\0');
  if (!GetStandardColorSpaceProfileW(nullptr, kLcsSrgb, srgb_path.data(), &srgb_len)) {
    return DisplayColorLut3D{};
  }

  PROFILE src_desc{};
  src_desc.dwType = PROFILE_FILENAME;
  src_desc.pProfileData = srgb_path.data();
  src_desc.cbDataSize =
      static_cast<DWORD>((std::wcslen(srgb_path.data()) + 1U) * sizeof(wchar_t));
  HPROFILE src_profile =
      OpenColorProfileW(&src_desc, PROFILE_READ, FILE_SHARE_READ, OPEN_EXISTING);
  if (src_profile == nullptr) {
    return DisplayColorLut3D{};
  }

  // 2. 从内存字节流打开目标显示器 ICC Profile（完整支持 v2/v4 矩阵、TRC 曲线与 3D LUT）。
  std::vector<std::uint8_t> icc_copy(icc_data, icc_data + icc_size);
  PROFILE dst_desc{};
  dst_desc.dwType = PROFILE_MEMBUFFER;
  dst_desc.pProfileData = icc_copy.data();
  dst_desc.cbDataSize = static_cast<DWORD>(icc_copy.size());
  HPROFILE dst_profile =
      OpenColorProfileW(&dst_desc, PROFILE_READ, FILE_SHARE_READ, OPEN_EXISTING);
  if (dst_profile == nullptr) {
    CloseColorProfile(src_profile);
    return DisplayColorLut3D{};
  }

  HPROFILE profiles[2] = {src_profile, dst_profile};
  DWORD intents[2] = {INTENT_RELATIVE_COLORIMETRIC, INTENT_RELATIVE_COLORIMETRIC};
  HTRANSFORM transform = CreateMultiProfileTransform(
      profiles, 2, intents, 2, BEST_MODE | USE_RELATIVE_COLORIMETRIC, INDEX_DONT_CARE);
  if (transform == nullptr) {
    CloseColorProfile(dst_profile);
    CloseColorProfile(src_profile);
    return DisplayColorLut3D{};
  }

  // 3. 构造 size^3 均匀 sRGB 网格（[b][g][r] 顺序与 Vulkan 3D 纹理坐标 (u=r, v=g, w=b) 一致）。
  const std::size_t total_points =
      static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * static_cast<std::size_t>(size);
  std::vector<COLOR> src_colors(total_points);
  std::vector<COLOR> dst_colors(total_points);
  const double inv_n = 1.0 / static_cast<double>(size - 1U);

  std::size_t idx = 0;
  for (std::uint32_t b = 0; b < size; ++b) {
    const WORD bv = float_to_u16(static_cast<double>(b) * inv_n);
    for (std::uint32_t g = 0; g < size; ++g) {
      const WORD gv = float_to_u16(static_cast<double>(g) * inv_n);
      for (std::uint32_t r = 0; r < size; ++r) {
        COLOR c{};
        c.rgb.red = float_to_u16(static_cast<double>(r) * inv_n);
        c.rgb.green = gv;
        c.rgb.blue = bv;
        src_colors[idx++] = c;
      }
    }
  }

  const BOOL ok = TranslateColors(transform, src_colors.data(), static_cast<DWORD>(total_points),
                                  COLOR_RGB, dst_colors.data(), COLOR_RGB);
  DeleteColorTransform(transform);
  CloseColorProfile(dst_profile);
  CloseColorProfile(src_profile);
  if (!ok) {
    return DisplayColorLut3D{};
  }

  // 4. 检测是否近似恒等变换（标准 sRGB ICC）：若所有采样点偏差均 < 0.2%，返回空让上层直通或走 EDID。
  std::uint32_t max_diff = 0;
  auto packed = std::make_shared<std::vector<std::uint16_t>>(total_points * 4U);
  for (std::size_t i = 0; i < total_points; ++i) {
    const WORD sr = src_colors[i].rgb.red;
    const WORD sg = src_colors[i].rgb.green;
    const WORD sb = src_colors[i].rgb.blue;
    const WORD dr = dst_colors[i].rgb.red;
    const WORD dg = dst_colors[i].rgb.green;
    const WORD db = dst_colors[i].rgb.blue;
    const std::uint32_t diff_r = dr > sr ? (dr - sr) : (sr - dr);
    const std::uint32_t diff_g = dg > sg ? (dg - sg) : (sg - dg);
    const std::uint32_t diff_b = db > sb ? (db - sb) : (sb - db);
    max_diff = std::max({max_diff, diff_r, diff_g, diff_b});

    (*packed)[i * 4U + 0U] = dr;
    (*packed)[i * 4U + 1U] = dg;
    (*packed)[i * 4U + 2U] = db;
    (*packed)[i * 4U + 3U] = 65535U;
  }
  if (max_diff < 128U) {
    return DisplayColorLut3D{};
  }

  DisplayColorLut3D lut;
  lut.size = size;
  lut.generation = next_lut_generation();
  lut.rgba16_unorm = std::move(packed);
  return lut;
} catch (...) {
  return DisplayColorLut3D{};
}

DisplayColorLut3D bake_display_lut3d_from_matrix(const DisplayColorMatrix3x3& matrix,
                                                 std::uint32_t size) noexcept try {
  if (!matrix.enabled || size < 2 || size > 65) {
    return DisplayColorLut3D{};
  }
  const std::size_t total_points =
      static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * static_cast<std::size_t>(size);
  auto packed = std::make_shared<std::vector<std::uint16_t>>(total_points * 4U);
  const double inv_n = 1.0 / static_cast<double>(size - 1U);

  std::size_t idx = 0;
  for (std::uint32_t b = 0; b < size; ++b) {
    const double lb = srgb_to_linear_ch(static_cast<double>(b) * inv_n);
    for (std::uint32_t g = 0; g < size; ++g) {
      const double lg = srgb_to_linear_ch(static_cast<double>(g) * inv_n);
      for (std::uint32_t r = 0; r < size; ++r) {
        const double lr = srgb_to_linear_ch(static_cast<double>(r) * inv_n);
        const double mr = static_cast<double>(matrix.row0[0]) * lr +
                          static_cast<double>(matrix.row0[1]) * lg +
                          static_cast<double>(matrix.row0[2]) * lb;
        const double mg = static_cast<double>(matrix.row1[0]) * lr +
                          static_cast<double>(matrix.row1[1]) * lg +
                          static_cast<double>(matrix.row1[2]) * lb;
        const double mb = static_cast<double>(matrix.row2[0]) * lr +
                          static_cast<double>(matrix.row2[1]) * lg +
                          static_cast<double>(matrix.row2[2]) * lb;
        (*packed)[idx * 4U + 0U] = float_to_u16(linear_to_srgb_ch(mr));
        (*packed)[idx * 4U + 1U] = float_to_u16(linear_to_srgb_ch(mg));
        (*packed)[idx * 4U + 2U] = float_to_u16(linear_to_srgb_ch(mb));
        (*packed)[idx * 4U + 3U] = 65535U;
        ++idx;
      }
    }
  }

  DisplayColorLut3D lut;
  lut.size = size;
  lut.generation = next_lut_generation();
  lut.rgba16_unorm = std::move(packed);
  return lut;
} catch (...) {
  return DisplayColorLut3D{};
}

DisplayColorProfile query_window_display_color_profile(void* hwnd_raw) noexcept try {
  DisplayColorProfile profile{};
  HWND hwnd = static_cast<HWND>(hwnd_raw);
  HMONITOR monitor =
      hwnd != nullptr ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
  if (monitor == nullptr) {
    return profile;
  }

  MONITORINFOEXW mon_info{};
  mon_info.cbSize = sizeof(mon_info);
  if (!GetMonitorInfoW(monitor, &mon_info)) {
    return profile;
  }

  // 若系统已启用 Win11 ACM（自动色彩管理）或 HDR，则 DWM 已自动对 sRGB 窗口做色域映射，
  // 本端必须直通单位阵避免二次压缩。
  if (is_monitor_advanced_color_enabled(mon_info.szDevice)) {
    profile.matrix.enabled = false;
    profile.matrix.advanced_color_active = true;
    return profile;
  }

  // 1. 优先读取该显示器绑定的 ICC Profile：
  //    先通过 Windows WCS/ICM 烘焙完整 33³ 3D LUT（覆盖矩阵 + TRC/Gamma 曲线 + 校色 LUT），
  //    同时解析 3×3 矩阵作为兜底。
  HDC mon_dc = CreateDCW(L"DISPLAY", mon_info.szDevice, nullptr, nullptr);
  if (mon_dc != nullptr) {
    DWORD path_len = 0;
    GetICMProfileW(mon_dc, &path_len, nullptr);
    if (path_len > 1 && path_len < 4096) {
      std::vector<wchar_t> path(path_len, L'\0');
      if (GetICMProfileW(mon_dc, &path_len, path.data())) {
        std::ifstream ifs(path.data(), std::ios::binary | std::ios::ate);
        if (ifs) {
          const auto sz = ifs.tellg();
          if (sz > 132 && sz < std::streamoff{16} * 1024 * 1024) {
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
            ifs.seekg(0, std::ios::beg);
            if (ifs.read(reinterpret_cast<char*>(bytes.data()), sz)) {
              profile.lut3d = bake_display_lut3d_from_icc(bytes.data(), bytes.size());
              profile.matrix = compute_display_color_from_icc(bytes.data(), bytes.size());
              if (profile.lut3d.valid() || profile.matrix.enabled) {
                DeleteDC(mon_dc);
                return profile;
              }
            }
          }
        }
      }
    }
    DeleteDC(mon_dc);
  }

  // 2. 兜底查询 DXGIOutput6 原生 EDID 三原色坐标，并同步烘焙 3D LUT 与 3×3 矩阵。
  DisplayColorMatrix3x3 dxgi_mat{};
  if (query_dxgi_output_primaries(monitor, dxgi_mat) && dxgi_mat.enabled) {
    profile.matrix = dxgi_mat;
    profile.lut3d = bake_display_lut3d_from_matrix(dxgi_mat);
    return profile;
  }
  return profile;
} catch (...) {
  return DisplayColorProfile{};
}

DisplayColorMatrix3x3 query_window_display_color(void* hwnd_raw) noexcept {
  return query_window_display_color_profile(hwnd_raw).matrix;
}

}  // namespace yacut::platform::windows
