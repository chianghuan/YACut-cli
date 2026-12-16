// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/color_management.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "yacut/core/color_math.hpp"

#if defined(YACUT_HAS_OCIO) && YACUT_HAS_OCIO
#include "yacut/core/ocio_color_backend.hpp"
#endif

namespace yacut::core {
namespace {

std::array<float, 3> apply_mat3(const color_math::Mat3& m, float r, float g, float b) noexcept {
  return {
      m.m[0][0] * r + m.m[0][1] * g + m.m[0][2] * b,
      m.m[1][0] * r + m.m[1][1] * g + m.m[1][2] * b,
      m.m[2][0] * r + m.m[2][1] * g + m.m[2][2] * b,
  };
}

std::array<float, 3> builtin_input_pixel(float r, float g, float b, const hal::ColorInfo& src,
                                         hal::ColorPrimaries working_primaries) noexcept {
  const std::uint32_t tf = color_math::transfer_code(src.transfer);
  std::array<float, 3> lin{};
  if (color_math::is_hdr_transfer_code(tf)) {
    lin = color_math::hdr_to_hdr_linear_rgb(r, g, b, tf);
  } else {
    lin = {color_math::to_linear(r, tf), color_math::to_linear(g, tf),
           color_math::to_linear(b, tf)};
  }
  const color_math::Mat3 gm = color_math::gamut_matrix(src.primaries, working_primaries);
  return apply_mat3(gm, lin[0], lin[1], lin[2]);
}

std::array<float, 3> builtin_output_pixel(float r, float g, float b,
                                          hal::ColorPrimaries working_primaries,
                                          const hal::ColorInfo& dst,
                                          const BakedColorLut3D* creative_lut) noexcept {
  const color_math::Mat3 gm = color_math::gamut_matrix(working_primaries, dst.primaries);
  const auto mapped = apply_mat3(gm, r, g, b);
  const std::uint32_t dst_tf = color_math::transfer_code(
      dst.transfer == hal::TransferFunction::unspecified ? hal::TransferFunction::sdr
                                                         : dst.transfer);
  auto enc = color_math::linear_to_encoded_rgb(mapped[0], mapped[1], mapped[2], dst_tf);
  if (creative_lut != nullptr && creative_lut->valid()) {
    enc = creative_lut->evaluate(enc[0], enc[1], enc[2]);
  }
  return enc;
}

// 轻量内置色彩后端（全平台/移动端零外部依赖）：
// - 基于 Bradford CAT + 精确传递函数 + 可选 .cube 3D LUT；
// - 作为移动端默认后端与无 OCIO 构建时的兜底实现。
class BuiltinColorBackend final : public IColorManagementBackend {
 public:
  BuiltinColorBackend(ColorManagementConfig cfg, std::shared_ptr<const BakedColorLut3D> creative)
      : config_(std::move(cfg)), creative_lut_(std::move(creative)) {}

  std::string_view backend_name() const noexcept override { return "builtin-color"; }
  std::string_view active_config_name() const noexcept override { return "builtin-bradford"; }
  bool is_ocio() const noexcept override { return false; }

  std::shared_ptr<const BakedColorLut3D> bake_input_lut(
      const hal::ColorInfo& /*src_color*/, hal::ColorPrimaries /*working_primaries*/,
      std::string_view /*src_space_override*/) const override {
    // 内置路径的 EOTF + Bradford 3×3 矩阵可直接由解析着色器执行，无需额外 3D LUT。
    return nullptr;
  }

  std::shared_ptr<const BakedColorLut3D> bake_output_lut(
      hal::ColorPrimaries working_primaries, const hal::ColorInfo& dst_color,
      std::string_view /*display_override*/, std::string_view /*view_override*/) const override {
    if (!creative_lut_) {
      return nullptr;
    }
    const std::string key = std::to_string(static_cast<int>(working_primaries)) + ":" +
                            std::to_string(static_cast<int>(dst_color.primaries)) + ":" +
                            std::to_string(static_cast<int>(dst_color.transfer));
    std::lock_guard<std::mutex> lock(cache_mutex_);
    if (const auto it = output_cache_.find(key); it != output_cache_.end()) {
      return it->second;
    }
    const std::uint32_t n = std::clamp(config_.lut_edge_size, 17U, 65U);
    auto baked = std::make_shared<BakedColorLut3D>();
    baked->edge_size = n;
    baked->shaper = ColorShaperMode::acescct;
    baked->description = "builtin+cube:" + creative_lut_->description;
    baked->rgba.resize(static_cast<std::size_t>(n) * n * n * 4U);
    const float inv = 1.0F / static_cast<float>(n - 1U);
    for (std::uint32_t bz = 0; bz < n; ++bz) {
      const float lb = color_math::acescct_decode(static_cast<float>(bz) * inv);
      for (std::uint32_t gy = 0; gy < n; ++gy) {
        const float lg = color_math::acescct_decode(static_cast<float>(gy) * inv);
        for (std::uint32_t rx = 0; rx < n; ++rx) {
          const float lr = color_math::acescct_decode(static_cast<float>(rx) * inv);
          const auto out =
              builtin_output_pixel(lr, lg, lb, working_primaries, dst_color, creative_lut_.get());
          const std::size_t idx =
              ((static_cast<std::size_t>(bz) * n + gy) * n + rx) * 4U;
          baked->rgba[idx + 0U] = out[0];
          baked->rgba[idx + 1U] = out[1];
          baked->rgba[idx + 2U] = out[2];
          baked->rgba[idx + 3U] = 1.0F;
        }
      }
    }
    baked->compute_hash();
    output_cache_.emplace(key, baked);
    return baked;
  }

  Status apply_input_cpu(std::span<float> rgb_triplets, const hal::ColorInfo& src_color,
                         hal::ColorPrimaries working_primaries,
                         std::string_view /*src_space_override*/) const override {
    if (rgb_triplets.size() % 3U != 0U) {
      return ErrorCode::invalid_argument;
    }
    for (std::size_t i = 0; i < rgb_triplets.size(); i += 3U) {
      const auto out = builtin_input_pixel(rgb_triplets[i], rgb_triplets[i + 1U],
                                           rgb_triplets[i + 2U], src_color, working_primaries);
      rgb_triplets[i + 0U] = out[0];
      rgb_triplets[i + 1U] = out[1];
      rgb_triplets[i + 2U] = out[2];
    }
    return {};
  }

  Status apply_output_cpu(std::span<float> rgb_triplets, hal::ColorPrimaries working_primaries,
                          const hal::ColorInfo& dst_color, std::string_view /*display_override*/,
                          std::string_view /*view_override*/) const override {
    if (rgb_triplets.size() % 3U != 0U) {
      return ErrorCode::invalid_argument;
    }
    for (std::size_t i = 0; i < rgb_triplets.size(); i += 3U) {
      const auto out = builtin_output_pixel(rgb_triplets[i], rgb_triplets[i + 1U],
                                            rgb_triplets[i + 2U], working_primaries, dst_color,
                                            creative_lut_.get());
      rgb_triplets[i + 0U] = out[0];
      rgb_triplets[i + 1U] = out[1];
      rgb_triplets[i + 2U] = out[2];
    }
    return {};
  }

  std::vector<std::string> color_spaces() const override {
    return {"Linear Rec.709 (sRGB)", "Linear P3-D65", "Linear Rec.2020", "ACEScg", "ACES2065-1"};
  }

  std::vector<std::string> displays() const override {
    return {"Rec.709", "Display P3", "Rec.2020 PQ", "Rec.2020 HLG"};
  }

  std::vector<std::string> views(std::string_view /*display*/) const override {
    return {"Standard"};
  }

 private:
  ColorManagementConfig config_;
  std::shared_ptr<const BakedColorLut3D> creative_lut_;
  mutable std::mutex cache_mutex_;
  mutable std::unordered_map<std::string, std::shared_ptr<const BakedColorLut3D>> output_cache_;
};

}  // namespace

bool ocio_backend_available() noexcept {
#if defined(YACUT_HAS_OCIO) && YACUT_HAS_OCIO
  return true;
#else
  return false;
#endif
}

Expected<std::unique_ptr<IColorManagementBackend>> create_color_management_backend(
    const ColorManagementConfig& config) {
  std::shared_ptr<const BakedColorLut3D> creative_lut;
  if (!config.creative_lut_cube_path.empty()) {
    Expected<BakedColorLut3D> loaded = load_cube_lut_file(config.creative_lut_cube_path);
    if (!loaded) {
      return loaded.error();
    }
    creative_lut = std::make_shared<BakedColorLut3D>(std::move(loaded.value()));
  }

#if defined(YACUT_HAS_OCIO) && YACUT_HAS_OCIO
  return create_ocio_color_backend(config, std::move(creative_lut));
#else
  if (!config.ocio_config_path.empty()) {
    return ErrorCode::unsupported_format;
  }
  return std::unique_ptr<IColorManagementBackend>(
      std::make_unique<BuiltinColorBackend>(config, std::move(creative_lut)));
#endif
}

}  // namespace yacut::core
