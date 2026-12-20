// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/ocio_color_backend.hpp"

#include <OpenColorIO/OpenColorIO.h>

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/color_math.hpp"

namespace OCIO = OCIO_NAMESPACE;

namespace yacut::core {
namespace {

std::string to_lower_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

bool contains_icase(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  return to_lower_ascii(haystack).find(to_lower_ascii(needle)) != std::string::npos;
}

// 挑选内置 ACES 2.0 Studio/CG 配置（优先推荐版 studio-config + aces-v2）。
std::string select_builtin_aces2_config_name() {
  const OCIO::BuiltinConfigRegistry& reg = OCIO::BuiltinConfigRegistry::Get();
  const std::size_t count = reg.getNumBuiltinConfigs();
  std::string best_studio_aces2_rec;
  std::string best_studio_aces2;
  std::string best_cg_aces2;
  std::string best_recommended;
  std::string first_any;

  for (std::size_t i = 0; i < count; ++i) {
    const char* raw = reg.getBuiltinConfigName(i);
    if (raw == nullptr || raw[0] == '\0') {
      continue;
    }
    const std::string name(raw);
    if (first_any.empty()) {
      first_any = name;
    }
    const bool rec = reg.isBuiltinConfigRecommended(i);
    if (rec && best_recommended.empty()) {
      best_recommended = name;
    }
    const bool is_aces2 = contains_icase(name, "aces-v2");
    const bool is_studio = contains_icase(name, "studio-config");
    const bool is_cg = contains_icase(name, "cg-config");
    if (is_studio && is_aces2) {
      if (rec) {
        best_studio_aces2_rec = name;
      }
      best_studio_aces2 = name;
    } else if (is_cg && is_aces2) {
      best_cg_aces2 = name;
    }
  }

  if (!best_studio_aces2_rec.empty()) {
    return best_studio_aces2_rec;
  }
  if (!best_studio_aces2.empty()) {
    return best_studio_aces2;
  }
  if (!best_cg_aces2.empty()) {
    return best_cg_aces2;
  }
  if (!best_recommended.empty()) {
    return best_recommended;
  }
  return first_any.empty() ? std::string("ocio://studio-config-latest") : first_any;
}

std::string find_colorspace_by_candidates(const OCIO::ConstConfigRcPtr& cfg,
                                          std::initializer_list<const char*> exact_candidates,
                                          std::initializer_list<const char*> substr_hints = {}) {
  for (const char* cand : exact_candidates) {
    if (cand != nullptr && cand[0] != '\0' && cfg->getColorSpace(cand) != nullptr) {
      return std::string(cand);
    }
  }
  const int n = cfg->getNumColorSpaces();
  for (const char* hint : substr_hints) {
    if (hint == nullptr || hint[0] == '\0') {
      continue;
    }
    for (int i = 0; i < n; ++i) {
      const char* cs_name = cfg->getColorSpaceNameByIndex(i);
      if (cs_name != nullptr && contains_icase(cs_name, hint)) {
        return std::string(cs_name);
      }
    }
  }
  return {};
}

std::string resolve_working_colorspace(const OCIO::ConstConfigRcPtr& cfg,
                                       ColorPrimaries working_primaries,
                                       std::string_view override_name) {
  if (!override_name.empty()) {
    const std::string s(override_name);
    if (cfg->getColorSpace(s.c_str()) != nullptr) {
      return s;
    }
  }
  switch (working_primaries) {
    case ColorPrimaries::aces_ap1:
      return find_colorspace_by_candidates(
          cfg, {"ACEScg", "ACES - ACEScg", "scene_linear"}, {"acescg", "ap1"});
    case ColorPrimaries::aces_ap0:
      return find_colorspace_by_candidates(
          cfg, {"ACES2065-1", "ACES - ACES2065-1"}, {"aces2065", "ap0"});
    case ColorPrimaries::display_p3:
      return find_colorspace_by_candidates(
          cfg, {"Linear P3-D65", "Utility - Linear - P3-D65", "ACEScg"}, {"linear p3", "acescg"});
    case ColorPrimaries::bt2020:
      return find_colorspace_by_candidates(
          cfg, {"Linear Rec.2020", "Utility - Linear - Rec.2020", "ACEScg"},
          {"linear rec.2020", "acescg"});
    case ColorPrimaries::bt709:
    case ColorPrimaries::bt601:
    case ColorPrimaries::unspecified:
    default:
      return find_colorspace_by_candidates(
          cfg,
          {"Linear Rec.709 (sRGB)", "Utility - Linear - sRGB", "Linear sRGB", "scene_linear",
           "ACEScg"},
          {"linear rec.709", "linear srgb", "acescg"});
  }
}

std::string resolve_source_colorspace(const OCIO::ConstConfigRcPtr& cfg,
                                      const ColorInfo& src,
                                      std::string_view override_name) {
  if (!override_name.empty()) {
    const std::string s(override_name);
    if (cfg->getColorSpace(s.c_str()) != nullptr) {
      return s;
    }
  }

  // 1. 电影机 Log 与 ACES Log 空间优先精确匹配。
  switch (src.transfer) {
    case TransferFunction::aces_cc:
      return find_colorspace_by_candidates(cfg, {"ACEScc", "ACES - ACEScc"}, {"acescc"});
    case TransferFunction::aces_cct:
      return find_colorspace_by_candidates(cfg, {"ACEScct", "ACES - ACEScct"}, {"acescct"});
    case TransferFunction::s_log3:
      return find_colorspace_by_candidates(
          cfg,
          {"S-Log3 S-Gamut3.Cine", "Sony S-Log3 S-Gamut3.Cine",
           "Input - Sony - S-Log3 - S-Gamut3.Cine"},
          {"s-log3", "slog3"});
    case TransferFunction::arri_logc3:
      return find_colorspace_by_candidates(
          cfg,
          {"ARRI LogC3 (EI800)", "ARRI LogC3 (EI800) - Wide Gamut 3",
           "Input - ARRI - V3 LogC (EI800) - Wide Gamut"},
          {"logc3", "logc"});
    case TransferFunction::arri_logc4:
      return find_colorspace_by_candidates(
          cfg, {"ARRI LogC4", "ARRI LogC4 - Wide Gamut 4"}, {"logc4"});
    case TransferFunction::apple_log:
      return find_colorspace_by_candidates(cfg, {"Apple Log Profile", "Apple Log"}, {"apple log"});
    case TransferFunction::canon_log2:
      return find_colorspace_by_candidates(
          cfg, {"CanonLog2 CinemaGamut D55", "Canon Log 2 Cinema Gamut"}, {"canonlog2", "canon"});
    case TransferFunction::v_log:
      return find_colorspace_by_candidates(cfg, {"V-Log V-Gamut", "Panasonic V-Log V-Gamut"},
                                           {"v-log"});
    case TransferFunction::d_log:
      return find_colorspace_by_candidates(cfg, {"D-Log D-Gamut", "DJI D-Log D-Gamut"}, {"d-log"});
    case TransferFunction::linear:
      return resolve_working_colorspace(cfg, src.primaries, {});
    case TransferFunction::pq:
      return find_colorspace_by_candidates(
          cfg, {"Rec.2100-PQ - Display", "ST2084-P3-D65 - Display"}, {"2100-pq", "pq"});
    case TransferFunction::hlg:
      return find_colorspace_by_candidates(cfg, {"Rec.2100-HLG - Display"}, {"2100-hlg", "hlg"});
    case TransferFunction::srgb:
      if (src.primaries == ColorPrimaries::display_p3) {
        return find_colorspace_by_candidates(
            cfg, {"sRGB Encoded P3-D65", "Display P3 - Display", "sRGB - Texture"},
            {"p3-d65", "display p3", "srgb"});
      }
      return find_colorspace_by_candidates(
          cfg, {"sRGB - Texture", "sRGB Encoded Rec.709 (sRGB)", "sRGB - Display", "sRGB"},
          {"srgb"});
    case TransferFunction::sdr:
    case TransferFunction::unspecified:
    default:
      break;
  }

  if (src.primaries == ColorPrimaries::display_p3) {
    return find_colorspace_by_candidates(
        cfg, {"Display P3 - Display", "sRGB Encoded P3-D65", "sRGB - Texture"},
        {"display p3", "p3-d65", "srgb"});
  }
  if (src.primaries == ColorPrimaries::aces_ap1) {
    return find_colorspace_by_candidates(cfg, {"ACEScg", "ACES - ACEScg"}, {"acescg"});
  }
  if (src.primaries == ColorPrimaries::aces_ap0) {
    return find_colorspace_by_candidates(cfg, {"ACES2065-1", "ACES - ACES2065-1"}, {"aces2065"});
  }
  return find_colorspace_by_candidates(
      cfg,
      {"Rec.1886 Rec.709 - Display", "Gamma 2.2 Rec.709 - Texture", "sRGB - Texture",
       "sRGB - Display", "Rec.709"},
      {"rec.709", "srgb"});
}

struct DisplayViewPair {
  std::string display;
  std::string view;
};

std::string pick_best_view_for_display(const OCIO::ConstConfigRcPtr& cfg,
                                       const std::string& display, bool prefer_hdr) {
  const int nviews = cfg->getNumViews(display.c_str());
  std::string aces2_match;
  std::string aces1_match;
  for (int i = 0; i < nviews; ++i) {
    const char* raw = cfg->getView(display.c_str(), i);
    if (raw == nullptr) {
      continue;
    }
    const std::string v(raw);
    if (contains_icase(v, "aces 2.0")) {
      if (prefer_hdr && contains_icase(v, "1000 nits")) {
        return v;
      }
      if (!prefer_hdr && contains_icase(v, "sdr")) {
        return v;
      }
      if (aces2_match.empty()) {
        aces2_match = v;
      }
    } else if (aces1_match.empty() && contains_icase(v, "aces 1.0")) {
      aces1_match = v;
    }
  }
  if (!aces2_match.empty()) {
    return aces2_match;
  }
  if (!aces1_match.empty()) {
    return aces1_match;
  }
  const char* def = cfg->getDefaultView(display.c_str());
  if (def != nullptr && def[0] != '\0') {
    return std::string(def);
  }
  if (nviews > 0) {
    const char* first = cfg->getView(display.c_str(), 0);
    if (first != nullptr) {
      return std::string(first);
    }
  }
  return {};
}

DisplayViewPair resolve_display_view(const OCIO::ConstConfigRcPtr& cfg,
                                     const ColorInfo& dst,
                                     std::string_view display_override,
                                     std::string_view view_override) {
  const int ndisp = cfg->getNumDisplays();
  auto find_display = [&](std::initializer_list<const char*> hints) -> std::string {
    for (const char* hint : hints) {
      for (int i = 0; i < ndisp; ++i) {
        const char* d = cfg->getDisplay(i);
        if (d != nullptr && contains_icase(d, hint)) {
          return std::string(d);
        }
      }
    }
    const char* def = cfg->getDefaultDisplay();
    if (def != nullptr && def[0] != '\0') {
      return std::string(def);
    }
    return (ndisp > 0 && cfg->getDisplay(0) != nullptr) ? std::string(cfg->getDisplay(0))
                                                        : std::string{};
  };

  DisplayViewPair res;
  if (!display_override.empty()) {
    const std::string ov(display_override);
    for (int i = 0; i < ndisp; ++i) {
      const char* d = cfg->getDisplay(i);
      if (d != nullptr && ov == d) {
        res.display = ov;
        break;
      }
    }
  }
  const bool want_hdr = dst.hdr();
  if (res.display.empty()) {
    if (dst.transfer == TransferFunction::pq) {
      res.display = find_display({"Rec.2100-PQ", "ST2084", "PQ"});
    } else if (dst.transfer == TransferFunction::hlg) {
      res.display = find_display({"Rec.2100-HLG", "HLG"});
    } else if (dst.primaries == ColorPrimaries::display_p3) {
      res.display = find_display({"Display P3", "P3-D65", "sRGB"});
    } else if (dst.transfer == TransferFunction::srgb) {
      res.display = find_display({"sRGB - Display", "sRGB", "Rec.709"});
    } else {
      res.display = find_display({"Rec.1886 Rec.709", "Rec.709", "sRGB"});
    }
  }

  if (res.display.empty()) {
    return res;
  }

  if (!view_override.empty()) {
    const std::string ov(view_override);
    const int nviews = cfg->getNumViews(res.display.c_str());
    for (int i = 0; i < nviews; ++i) {
      const char* v = cfg->getView(res.display.c_str(), i);
      if (v != nullptr && ov == v) {
        res.view = ov;
        break;
      }
    }
  }
  if (res.view.empty()) {
    res.view = pick_best_view_for_display(cfg, res.display, want_hdr);
  }
  return res;
}

// 将任意 OCIO CPUProcessor 一次性向量化烘焙进 65³ 浮点 3D LUT（单次 PackedImageDesc 调用仅数毫秒）。
std::shared_ptr<const BakedColorLut3D> bake_cpu_processor_to_lut3d(
    const OCIO::ConstCPUProcessorRcPtr& cpu_proc, std::uint32_t edge_size, ColorShaperMode shaper,
    const BakedColorLut3D* post_creative_lut, std::string description) {
  if (!cpu_proc) {
    return nullptr;
  }
  const std::uint32_t n = std::clamp(edge_size, 17U, 65U);
  const std::size_t total_points = static_cast<std::size_t>(n) * n * n;
  std::vector<float> rgb(total_points * 3U);
  const float inv = 1.0F / static_cast<float>(n - 1U);

  std::size_t cursor = 0;
  for (std::uint32_t bz = 0; bz < n; ++bz) {
    const float ub = static_cast<float>(bz) * inv;
    const float ib = (shaper == ColorShaperMode::acescct) ? color_math::acescct_decode(ub) : ub;
    for (std::uint32_t gy = 0; gy < n; ++gy) {
      const float ug = static_cast<float>(gy) * inv;
      const float ig = (shaper == ColorShaperMode::acescct) ? color_math::acescct_decode(ug) : ug;
      for (std::uint32_t rx = 0; rx < n; ++rx) {
        const float ur = static_cast<float>(rx) * inv;
        const float ir = (shaper == ColorShaperMode::acescct) ? color_math::acescct_decode(ur) : ur;
        rgb[cursor + 0U] = ir;
        rgb[cursor + 1U] = ig;
        rgb[cursor + 2U] = ib;
        cursor += 3U;
      }
    }
  }

  try {
    OCIO::PackedImageDesc img(rgb.data(), static_cast<long>(total_points), 1L, 3L);
    cpu_proc->apply(img);
  } catch (...) {
    return nullptr;
  }

  auto baked = std::make_shared<BakedColorLut3D>();
  baked->edge_size = n;
  baked->shaper = shaper;
  baked->description = std::move(description);
  baked->rgba.resize(total_points * 4U);
  const bool apply_post = (post_creative_lut != nullptr && post_creative_lut->valid());
  for (std::size_t i = 0; i < total_points; ++i) {
    float r = rgb[i * 3U + 0U];
    float g = rgb[i * 3U + 1U];
    float b = rgb[i * 3U + 2U];
    if (apply_post) {
      const auto post = post_creative_lut->evaluate(r, g, b);
      r = post[0];
      g = post[1];
      b = post[2];
    }
    baked->rgba[i * 4U + 0U] = r;
    baked->rgba[i * 4U + 1U] = g;
    baked->rgba[i * 4U + 2U] = b;
    baked->rgba[i * 4U + 3U] = 1.0F;
  }
  baked->compute_hash();
  return baked;
}

class OcioColorBackend final : public IColorManagementBackend {
 public:
  OcioColorBackend(OCIO::ConstConfigRcPtr ocio_cfg, std::string config_name,
                   ColorManagementConfig cfg, std::shared_ptr<const BakedColorLut3D> creative_lut)
      : ocio_config_(std::move(ocio_cfg)),
        config_name_(std::move(config_name)),
        config_(std::move(cfg)),
        creative_lut_(std::move(creative_lut)) {}

  std::string_view backend_name() const noexcept override { return "opencolorio-v2"; }
  std::string_view active_config_name() const noexcept override { return config_name_; }
  bool is_ocio() const noexcept override { return true; }

  std::shared_ptr<const BakedColorLut3D> bake_input_lut(
      const ColorInfo& src_color, ColorPrimaries working_primaries,
      std::string_view src_space_override) const override {
    const std::string src_cs = resolve_source_colorspace(ocio_config_, src_color, src_space_override);
    const std::string dst_cs =
        resolve_working_colorspace(ocio_config_, working_primaries, config_.working_color_space);
    if (src_cs.empty() || dst_cs.empty() || src_cs == dst_cs) {
      return nullptr;
    }

    const ColorShaperMode shaper = (src_color.transfer == TransferFunction::linear)
                                       ? ColorShaperMode::acescct
                                       : ColorShaperMode::none;
    const std::string cache_key =
        "in|" + src_cs + "->" + dst_cs + "|" + std::to_string(static_cast<int>(shaper));
    if (auto cached = find_cached_lut(cache_key)) {
      return cached;
    }

    OCIO::ConstCPUProcessorRcPtr cpu = build_input_cpu_processor(src_cs, dst_cs);
    if (!cpu) {
      return nullptr;
    }
    auto baked = bake_cpu_processor_to_lut3d(cpu, config_.lut_edge_size, shaper, nullptr,
                                             "ocio:idt:" + src_cs + "->" + dst_cs);
    if (!baked) {
      return nullptr;
    }
    store_cached_lut(cache_key, baked);
    return baked;
  }

  std::shared_ptr<const BakedColorLut3D> bake_output_lut(
      ColorPrimaries working_primaries, const ColorInfo& dst_color,
      std::string_view display_override, std::string_view view_override) const override {
    const std::string src_cs =
        resolve_working_colorspace(ocio_config_, working_primaries, config_.working_color_space);
    const std::string_view eff_disp_ov =
        display_override.empty() ? std::string_view(config_.display_name) : display_override;
    const std::string_view eff_view_ov =
        view_override.empty() ? std::string_view(config_.view_name) : view_override;
    const DisplayViewPair dv = resolve_display_view(ocio_config_, dst_color, eff_disp_ov, eff_view_ov);
    if (src_cs.empty() || dv.display.empty() || dv.view.empty()) {
      return nullptr;
    }

    const std::string cache_key =
        "out|" + src_cs + "->" + dv.display + "/" + dv.view + "|look=" + config_.look_name;
    if (auto cached = find_cached_lut(cache_key)) {
      return cached;
    }

    OCIO::ConstCPUProcessorRcPtr cpu = build_output_cpu_processor(src_cs, dv.display, dv.view);
    if (!cpu) {
      return nullptr;
    }
    auto baked = bake_cpu_processor_to_lut3d(
        cpu, config_.lut_edge_size, ColorShaperMode::acescct, creative_lut_.get(),
        "ocio:odt:" + src_cs + "->" + dv.display + "/" + dv.view);
    if (!baked) {
      return nullptr;
    }
    store_cached_lut(cache_key, baked);
    return baked;
  }

  Status apply_input_cpu(std::span<float> rgb_triplets, const ColorInfo& src_color,
                         ColorPrimaries working_primaries,
                         std::string_view src_space_override) const override {
    if (rgb_triplets.size() % 3U != 0U) {
      return ErrorCode::invalid_argument;
    }
    if (rgb_triplets.empty()) {
      return {};
    }
    const std::string src_cs = resolve_source_colorspace(ocio_config_, src_color, src_space_override);
    const std::string dst_cs =
        resolve_working_colorspace(ocio_config_, working_primaries, config_.working_color_space);
    if (src_cs.empty() || dst_cs.empty()) {
      return ErrorCode::unsupported_format;
    }
    if (src_cs == dst_cs) {
      return {};
    }
    OCIO::ConstCPUProcessorRcPtr cpu = build_input_cpu_processor(src_cs, dst_cs);
    if (!cpu) {
      return ErrorCode::render_failed;
    }
    try {
      OCIO::PackedImageDesc img(rgb_triplets.data(),
                                static_cast<long>(rgb_triplets.size() / 3U), 1L, 3L);
      cpu->apply(img);
      return {};
    } catch (...) {
      return ErrorCode::render_failed;
    }
  }

  Status apply_output_cpu(std::span<float> rgb_triplets, ColorPrimaries working_primaries,
                          const ColorInfo& dst_color, std::string_view display_override,
                          std::string_view view_override) const override {
    if (rgb_triplets.size() % 3U != 0U) {
      return ErrorCode::invalid_argument;
    }
    if (rgb_triplets.empty()) {
      return {};
    }
    const std::string src_cs =
        resolve_working_colorspace(ocio_config_, working_primaries, config_.working_color_space);
    const std::string_view eff_disp_ov =
        display_override.empty() ? std::string_view(config_.display_name) : display_override;
    const std::string_view eff_view_ov =
        view_override.empty() ? std::string_view(config_.view_name) : view_override;
    const DisplayViewPair dv = resolve_display_view(ocio_config_, dst_color, eff_disp_ov, eff_view_ov);
    if (src_cs.empty() || dv.display.empty() || dv.view.empty()) {
      return ErrorCode::unsupported_format;
    }
    OCIO::ConstCPUProcessorRcPtr cpu = build_output_cpu_processor(src_cs, dv.display, dv.view);
    if (!cpu) {
      return ErrorCode::render_failed;
    }
    try {
      OCIO::PackedImageDesc img(rgb_triplets.data(),
                                static_cast<long>(rgb_triplets.size() / 3U), 1L, 3L);
      cpu->apply(img);
    } catch (...) {
      return ErrorCode::render_failed;
    }
    if (creative_lut_ && creative_lut_->valid()) {
      for (std::size_t i = 0; i < rgb_triplets.size(); i += 3U) {
        const auto post = creative_lut_->evaluate(rgb_triplets[i], rgb_triplets[i + 1U],
                                                  rgb_triplets[i + 2U]);
        rgb_triplets[i + 0U] = post[0];
        rgb_triplets[i + 1U] = post[1];
        rgb_triplets[i + 2U] = post[2];
      }
    }
    return {};
  }

  std::vector<std::string> color_spaces() const override {
    std::vector<std::string> out;
    const int n = ocio_config_->getNumColorSpaces();
    out.reserve(static_cast<std::size_t>(std::max(0, n)));
    for (int i = 0; i < n; ++i) {
      if (const char* name = ocio_config_->getColorSpaceNameByIndex(i); name != nullptr) {
        out.emplace_back(name);
      }
    }
    return out;
  }

  std::vector<std::string> displays() const override {
    std::vector<std::string> out;
    const int n = ocio_config_->getNumDisplays();
    out.reserve(static_cast<std::size_t>(std::max(0, n)));
    for (int i = 0; i < n; ++i) {
      if (const char* name = ocio_config_->getDisplay(i); name != nullptr) {
        out.emplace_back(name);
      }
    }
    return out;
  }

  std::vector<std::string> views(std::string_view display) const override {
    std::vector<std::string> out;
    const std::string disp(display);
    const int n = ocio_config_->getNumViews(disp.c_str());
    out.reserve(static_cast<std::size_t>(std::max(0, n)));
    for (int i = 0; i < n; ++i) {
      if (const char* name = ocio_config_->getView(disp.c_str(), i); name != nullptr) {
        out.emplace_back(name);
      }
    }
    return out;
  }

 private:
  OCIO::ConstCPUProcessorRcPtr build_input_cpu_processor(const std::string& src_cs,
                                                         const std::string& dst_cs) const {
    try {
      OCIO::ConstProcessorRcPtr proc = ocio_config_->getProcessor(src_cs.c_str(), dst_cs.c_str());
      return proc ? proc->getDefaultCPUProcessor() : nullptr;
    } catch (...) {
      return nullptr;
    }
  }

  OCIO::ConstCPUProcessorRcPtr build_output_cpu_processor(const std::string& src_cs,
                                                          const std::string& display,
                                                          const std::string& view) const {
    try {
      if (config_.look_name.empty()) {
        OCIO::ConstProcessorRcPtr proc = ocio_config_->getProcessor(
            src_cs.c_str(), display.c_str(), view.c_str(), OCIO::TRANSFORM_DIR_FORWARD);
        return proc ? proc->getDefaultCPUProcessor() : nullptr;
      }
      OCIO::DisplayViewTransformRcPtr dvt = OCIO::DisplayViewTransform::Create();
      dvt->setSrc(src_cs.c_str());
      dvt->setDisplay(display.c_str());
      dvt->setView(view.c_str());
      dvt->setDirection(OCIO::TRANSFORM_DIR_FORWARD);
      OCIO::LegacyViewingPipelineRcPtr vp = OCIO::LegacyViewingPipeline::Create();
      vp->setDisplayViewTransform(dvt);
      vp->setLooksOverrideEnabled(true);
      vp->setLooksOverride(config_.look_name.c_str());
      OCIO::ConstProcessorRcPtr proc =
          vp->getProcessor(ocio_config_, ocio_config_->getCurrentContext());
      return proc ? proc->getDefaultCPUProcessor() : nullptr;
    } catch (...) {
      return nullptr;
    }
  }

  static constexpr std::size_t kMaxCachedLuts = 32U;
  using LutLruList = std::list<std::pair<std::string, std::shared_ptr<const BakedColorLut3D>>>;

  std::shared_ptr<const BakedColorLut3D> find_cached_lut(const std::string& key) const {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    const auto it = lut_cache_.find(key);
    if (it == lut_cache_.end()) {
      return nullptr;
    }
    lut_lru_.splice(lut_lru_.begin(), lut_lru_, it->second);
    return it->second->second;
  }

  void store_cached_lut(const std::string& key,
                        const std::shared_ptr<const BakedColorLut3D>& baked) const {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    const auto it = lut_cache_.find(key);
    if (it != lut_cache_.end()) {
      it->second->second = baked;
      lut_lru_.splice(lut_lru_.begin(), lut_lru_, it->second);
      return;
    }
    if (lut_lru_.size() >= kMaxCachedLuts) {
      lut_cache_.erase(lut_lru_.back().first);
      lut_lru_.pop_back();
    }
    lut_lru_.emplace_front(key, baked);
    lut_cache_.emplace(key, lut_lru_.begin());
  }

  OCIO::ConstConfigRcPtr ocio_config_;
  std::string config_name_;
  ColorManagementConfig config_;
  std::shared_ptr<const BakedColorLut3D> creative_lut_;
  mutable std::mutex cache_mutex_;
  mutable LutLruList lut_lru_;
  mutable std::unordered_map<std::string, LutLruList::iterator> lut_cache_;
};

}  // namespace

Expected<std::unique_ptr<IColorManagementBackend>> create_ocio_color_backend(
    const ColorManagementConfig& config, std::shared_ptr<const BakedColorLut3D> creative_lut) {
  try {
    OCIO::ConstConfigRcPtr ocio_cfg;
    std::string cfg_name;
    if (!config.ocio_config_path.empty()) {
      ocio_cfg = OCIO::Config::CreateFromFile(config.ocio_config_path.c_str());
      cfg_name = config.ocio_config_path;
    } else {
      const std::string builtin = config.ocio_builtin_config.empty()
                                      ? select_builtin_aces2_config_name()
                                      : config.ocio_builtin_config;
      ocio_cfg = OCIO::Config::CreateFromBuiltinConfig(builtin.c_str());
      cfg_name = builtin;
    }
    if (!ocio_cfg) {
      return ErrorCode::backend_creation_failed;
    }
    ocio_cfg->validate();
    return std::unique_ptr<IColorManagementBackend>(std::make_unique<OcioColorBackend>(
        std::move(ocio_cfg), std::move(cfg_name), config, std::move(creative_lut)));
  } catch (...) {
    return ErrorCode::backend_creation_failed;
  }
}

}  // namespace yacut::core
