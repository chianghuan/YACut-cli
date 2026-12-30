// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/parse_number.hpp"
#include "yacut/draft/draft_loader_internal.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yacut::draft {
namespace {

using core::ErrorCode;
using core::Timestamp;
using detail::find_field;
using detail::parse_anim_double;
using detail::parse_anim_value_json;
using detail::push_warning;
using detail::read_bool;
using detail::read_int;
using detail::read_number;
using detail::read_string;
using detail::serialize_anim_double;
using detail::serialize_anim_value_json;
using nlohmann::json;

bool parse_positive_finite_double(std::string_view sv, double& out) noexcept {
  double val = 0.0;
  if (!core::parse_finite_double(sv, val) || val <= 0.0) {
    return false;
  }
  out = val;
  return true;
}

Timestamp ms_to_ns(std::int64_t ms) noexcept {
  constexpr std::int64_t kNsPerMs = 1'000'000;
  constexpr std::int64_t kMaxSafeMs = std::numeric_limits<std::int64_t>::max() / kNsPerMs;
  constexpr std::int64_t kMinSafeMs = std::numeric_limits<std::int64_t>::min() / kNsPerMs;
  const std::int64_t clamped = std::clamp(ms, kMinSafeMs, kMaxSafeMs);
  return Timestamp{clamped * kNsPerMs};
}

// ---------- 三段式 JSON -> DraftDocument 解析 ----------

std::uint32_t parse_version(const json& root, std::vector<std::string>& warnings) {
  if (find_field(root, "version") == nullptr) {
    return 1U;
  }
  const auto version = read_int(root, "version");
  if (!version) {
    warnings.push_back("version must be an integer; assuming 1");
    return 1U;
  }
  if (*version < 1) {
    warnings.push_back("draft version " + std::to_string(*version) + " is invalid; assuming 1");
    return 1U;
  }
  const std::int64_t capped =
      std::min<std::int64_t>(*version, std::numeric_limits<std::uint32_t>::max());
  return static_cast<std::uint32_t>(capped);
}

std::optional<core::MatrixCoefficients> parse_color_matrix(std::string_view name) noexcept {
  if (name == "bt709" || name == "rec709") return core::MatrixCoefficients::bt709;
  if (name == "bt601") return core::MatrixCoefficients::bt601;
  if (name == "bt2020" || name == "bt2020_ncl") return core::MatrixCoefficients::bt2020_ncl;
  if (name == "identity" || name == "rgb") return core::MatrixCoefficients::identity;
  return std::nullopt;
}

const char* color_matrix_name(core::MatrixCoefficients m) noexcept {
  switch (m) {
    case core::MatrixCoefficients::bt709:
      return "bt709";
    case core::MatrixCoefficients::bt601:
      return "bt601";
    case core::MatrixCoefficients::bt2020_ncl:
      return "bt2020_ncl";
    case core::MatrixCoefficients::identity:
      return "identity";
    default:
      return nullptr;
  }
}

std::optional<core::ColorRange> parse_color_range(std::string_view name) noexcept {
  if (name == "limited" || name == "tv" || name == "video") return core::ColorRange::limited;
  if (name == "full" || name == "pc") return core::ColorRange::full;
  return std::nullopt;
}

const char* color_range_name(core::ColorRange r) noexcept {
  switch (r) {
    case core::ColorRange::limited:
      return "limited";
    case core::ColorRange::full:
      return "full";
    default:
      return nullptr;
  }
}

std::optional<core::TransferFunction> parse_idt_transfer(std::string_view name) noexcept {
  if (name == "linear") return core::TransferFunction::linear;
  if (name == "bt709" || name == "rec709" || name == "bt1886" || name == "sdr") {
    return core::TransferFunction::sdr;
  }
  if (name == "srgb") return core::TransferFunction::srgb;
  if (name == "pq") return core::TransferFunction::pq;
  if (name == "hlg") return core::TransferFunction::hlg;
  return std::nullopt;
}

const char* idt_transfer_name(core::TransferFunction tf) noexcept {
  switch (tf) {
    case core::TransferFunction::linear:
      return "linear";
    case core::TransferFunction::sdr:
      return "bt709";
    case core::TransferFunction::srgb:
      return "srgb";
    case core::TransferFunction::pq:
      return "pq";
    case core::TransferFunction::hlg:
      return "hlg";
    default:
      return nullptr;
  }
}

std::optional<core::ColorPrimaries> parse_idt_primaries(std::string_view name) noexcept {
  if (name == "bt709" || name == "rec709") return core::ColorPrimaries::bt709;
  if (name == "bt601") return core::ColorPrimaries::bt601;
  if (name == "display_p3" || name == "p3") return core::ColorPrimaries::display_p3;
  if (name == "bt2020" || name == "rec2020") return core::ColorPrimaries::bt2020;
  if (name == "aces_ap0") return core::ColorPrimaries::aces_ap0;
  if (name == "aces_ap1" || name == "acescg") return core::ColorPrimaries::aces_ap1;
  return std::nullopt;
}

const char* idt_primaries_name(core::ColorPrimaries p) noexcept {
  switch (p) {
    case core::ColorPrimaries::bt709:
      return "bt709";
    case core::ColorPrimaries::bt601:
      return "bt601";
    case core::ColorPrimaries::display_p3:
      return "display_p3";
    case core::ColorPrimaries::bt2020:
      return "bt2020";
    case core::ColorPrimaries::aces_ap0:
      return "aces_ap0";
    case core::ColorPrimaries::aces_ap1:
      return "aces_ap1";
    default:
      return nullptr;
  }
}

std::optional<core::BlendMode> parse_blend_mode(std::string_view name) noexcept {
  if (name == "normal" || name == "source_over") return core::BlendMode::source_over;
  if (name == "add") return core::BlendMode::add;
  if (name == "multiply") return core::BlendMode::multiply;
  if (name == "screen") return core::BlendMode::screen;
  if (name == "overlay") return core::BlendMode::overlay;
  if (name == "soft_light") return core::BlendMode::soft_light;
  return std::nullopt;
}

const char* blend_mode_name(core::BlendMode mode) noexcept {
  switch (mode) {
    case core::BlendMode::source_over:
      return "source_over";
    case core::BlendMode::add:
      return "add";
    case core::BlendMode::multiply:
      return "multiply";
    case core::BlendMode::screen:
      return "screen";
    case core::BlendMode::overlay:
      return "overlay";
    case core::BlendMode::soft_light:
      return "soft_light";
  }
  return "source_over";
}

const char* track_kind_name(TrackKind kind) noexcept {
  switch (kind) {
    case TrackKind::video:
      return "video";
    case TrackKind::audio:
      return "audio";
    case TrackKind::subtitle:
      return "subtitle";
  }
  return "video";
}

const char* clip_kind_name(ClipKind kind) noexcept {
  switch (kind) {
    case ClipKind::video:
      return "video";
    case ClipKind::image:
      return "image";
    case ClipKind::audio:
      return "audio";
    case ClipKind::text:
      return "text";
    case ClipKind::adjustment:
      return "adjustment";
    case ClipKind::generator:
      return "generator";
  }
  return "video";
}

std::optional<core::LayerSizingMode> parse_sizing_mode(std::string_view name) noexcept {
  if (name == "fit_canvas") return core::LayerSizingMode::fit_canvas;
  if (name == "native_size") return core::LayerSizingMode::native_size;
  return std::nullopt;
}

const char* sizing_mode_name(core::LayerSizingMode mode) noexcept {
  return mode == core::LayerSizingMode::native_size ? "native_size" : "fit_canvas";
}

std::optional<DraftInlineEffectKind> parse_inline_effect_kind(std::string_view name) noexcept {
  if (name == "generator") return DraftInlineEffectKind::generator;
  if (name == "filter") return DraftInlineEffectKind::filter;
  if (name == "transition") return DraftInlineEffectKind::transition;
  return std::nullopt;
}

const char* inline_effect_kind_name(DraftInlineEffectKind kind) noexcept {
  switch (kind) {
    case DraftInlineEffectKind::generator:
      return "generator";
    case DraftInlineEffectKind::filter:
      return "filter";
    case DraftInlineEffectKind::transition:
      return "transition";
  }
  return "generator";
}

std::optional<core::MaskMode> parse_mask_mode(std::string_view name) noexcept {
  if (name == "alpha") return core::MaskMode::alpha;
  if (name == "inv_alpha") return core::MaskMode::inv_alpha;
  if (name == "luma") return core::MaskMode::luma;
  if (name == "inv_luma") return core::MaskMode::inv_luma;
  return std::nullopt;
}

const char* transition_layout_name(TransitionLayout layout) noexcept {
  return layout == TransitionLayout::ripple ? "ripple" : "handle";
}

std::optional<TransitionLayout> parse_transition_layout(std::string_view name) noexcept {
  if (name == "handle") {
    return TransitionLayout::handle;
  }
  if (name == "ripple") {
    return TransitionLayout::ripple;
  }
  return std::nullopt;
}

const char* overflow_policy_name(core::EdgeOverflowPolicy policy) noexcept {
  switch (policy) {
    case core::EdgeOverflowPolicy::transparent:
      return "transparent";
    case core::EdgeOverflowPolicy::freeze_edge:
      return "freeze_edge";
    case core::EdgeOverflowPolicy::loop:
      return "loop";
  }
  return "freeze_edge";
}

std::optional<core::EdgeOverflowPolicy> parse_overflow_policy(std::string_view name) noexcept {
  if (name == "transparent") {
    return core::EdgeOverflowPolicy::transparent;
  }
  if (name == "freeze_edge") {
    return core::EdgeOverflowPolicy::freeze_edge;
  }
  if (name == "loop") {
    return core::EdgeOverflowPolicy::loop;
  }
  return std::nullopt;
}

std::optional<DraftViewBox> parse_view_box_field(const json& vb_field, const std::string& label,
                                                 std::vector<std::string>& warnings) {
  auto to_pos_u32 = [](const json& v) -> std::optional<std::uint32_t> {
    if (v.is_number_unsigned()) {
      const auto u = v.get<std::uint64_t>();
      if (u > 0U && u <= std::numeric_limits<std::uint32_t>::max()) {
        return static_cast<std::uint32_t>(u);
      }
      return std::nullopt;
    }
    if (v.is_number_integer()) {
      const auto i = v.get<std::int64_t>();
      if (i > 0 && static_cast<std::uint64_t>(i) <= std::numeric_limits<std::uint32_t>::max()) {
        return static_cast<std::uint32_t>(i);
      }
    }
    return std::nullopt;
  };
  if (vb_field.is_array() && vb_field.size() == 2U) {
    const auto w = to_pos_u32(vb_field[0]);
    const auto h = to_pos_u32(vb_field[1]);
    if (w.has_value() && h.has_value()) {
      return DraftViewBox{*w, *h};
    }
  } else if (vb_field.is_object()) {
    const json* wf = find_field(vb_field, "width");
    const json* hf = find_field(vb_field, "height");
    const auto w = (wf != nullptr) ? to_pos_u32(*wf) : std::nullopt;
    const auto h = (hf != nullptr) ? to_pos_u32(*hf) : std::nullopt;
    if (w.has_value() && h.has_value()) {
      return DraftViewBox{*w, *h};
    }
  }
  warnings.push_back(label + ": must be [width, height] or {width, height} with positive integers; ignored");
  return std::nullopt;
}

std::vector<DraftInlineTextureDecl> parse_inline_textures_array(
    const json& tex_arr, const std::string& label, std::vector<std::string>& warnings) {
  std::vector<DraftInlineTextureDecl> out;
  if (!tex_arr.is_array()) {
    warnings.push_back(label + ": must be an array; ignored");
    return out;
  }
  std::unordered_set<std::uint32_t> seen_bindings;
  std::unordered_set<std::string> seen_names;
  out.reserve(tex_arr.size());
  for (std::size_t i = 0; i < tex_arr.size(); ++i) {
    const json& item = tex_arr[i];
    const std::string tlabel = label + "[" + std::to_string(i) + "]";
    if (!item.is_object()) {
      warnings.push_back(tlabel + ": must be an object; skipped");
      continue;
    }
    const auto binding = read_int(item, "binding");
    const auto name = read_string(item, "name");
    if (!binding.has_value() || *binding <= 0 ||
        static_cast<std::uint64_t>(*binding) > std::numeric_limits<std::uint32_t>::max() ||
        !name.has_value() || name->empty()) {
      warnings.push_back(tlabel + ": requires binding >= 1 and non-empty name; skipped");
      continue;
    }
    const auto b_u32 = static_cast<std::uint32_t>(*binding);
    if (!seen_bindings.insert(b_u32).second || !seen_names.insert(*name).second) {
      warnings.push_back(tlabel + ": duplicate texture binding or name; skipped");
      continue;
    }
    DraftInlineTextureDecl decl;
    decl.binding = b_u32;
    decl.name = *name;
    if (const auto src = read_string(item, "source"); src.has_value() && !src->empty()) {
      decl.source = *src;
    }
    if (const auto p = read_string(item, "path"); p.has_value()) {
      decl.path = *p;
    }
    if (const auto cm = read_string(item, "color_mode"); cm.has_value() && !cm->empty()) {
      decl.color_mode = *cm;
    }
    if (const auto flt = read_string(item, "filter"); flt.has_value() && !flt->empty()) {
      decl.filter = *flt;
    }
    if (const auto addr = read_string(item, "address"); addr.has_value() && !addr->empty()) {
      decl.address = *addr;
    }
    out.push_back(std::move(decl));
  }
  return out;
}

json serialize_inline_textures_array(const std::vector<DraftInlineTextureDecl>& textures) {
  json arr = json::array();
  const DraftInlineTextureDecl def{};
  for (const DraftInlineTextureDecl& t : textures) {
    json item = json{{"binding", t.binding}, {"name", t.name}, {"source", t.source}};
    if (!t.path.empty()) item["path"] = t.path;
    if (t.color_mode != def.color_mode) item["color_mode"] = t.color_mode;
    if (t.filter != def.filter) item["filter"] = t.filter;
    if (t.address != def.address) item["address"] = t.address;
    arr.push_back(std::move(item));
  }
  return arr;
}

void parse_inline_uniform_map(const json& umap_obj, const std::string& label,
                              std::map<std::string, std::string>& dst,
                              std::vector<std::string>& warnings) {
  if (!umap_obj.is_object()) {
    warnings.push_back(label + ": must be an object; ignored");
    return;
  }
  for (auto it = umap_obj.begin(); it != umap_obj.end(); ++it) {
    if (it.key().empty()) {
      warnings.push_back(label + ": empty uniform key; skipped");
      continue;
    }
    if (it.value().is_null()) {
      dst[it.key()] = std::string{};
    } else if (it.value().is_string()) {
      dst[it.key()] = it.value().get<std::string>();
    } else {
      warnings.push_back(label + "." + it.key() + ": must be string or null; skipped");
    }
  }
}

json serialize_inline_uniform_map(const std::map<std::string, std::string>& umap) {
  json out = json::object();
  for (const auto& [k, v] : umap) {
    if (v.empty()) {
      out[k] = nullptr;
    } else {
      out[k] = v;
    }
  }
  return out;
}

core::EvaluatedValue make_zero_evaluated_value(core::AnimValueType type) {
  switch (type) {
    case core::AnimValueType::f64:
      return 0.0;
    case core::AnimValueType::i64:
      return std::int64_t{0};
    case core::AnimValueType::big_number:
      return core::BigNumber{};
    case core::AnimValueType::boolean:
      return false;
    case core::AnimValueType::vec2:
      return core::Vec2{};
    case core::AnimValueType::vec3:
      return core::Vec3{};
    case core::AnimValueType::vec4:
      return core::Vec4{};
    case core::AnimValueType::color_rgba:
      return core::ColorRGBA{};
    case core::AnimValueType::string:
      return std::string{};
  }
  return 0.0;
}

bool is_valid_output_port_name(std::string_view name) noexcept {
  return !name.empty() && name != "input_a" && name != "input_b" && !name.starts_with("rt_") &&
         !name.starts_with("builtin:");
}

DraftInlineEffect parse_inline_effect_asset(const json& val, const std::string& id,
                                            std::vector<std::string>& warnings) {
  const std::string label = "asset '" + id + "'";
  DraftInlineEffect fx;

  if (const json* ek = find_field(val, "effect_kind"); ek != nullptr && !ek->is_null()) {
    if (ek->is_string()) {
      if (const auto parsed = parse_inline_effect_kind(ek->get<std::string>());
          parsed.has_value()) {
        fx.effect_kind = *parsed;
      } else {
        warnings.push_back(label + ".effect_kind: unknown value; using generator");
      }
    } else {
      warnings.push_back(label + ".effect_kind: must be a string; using generator");
    }
  }

  if (const json* vb = find_field(val, "view_box"); vb != nullptr && !vb->is_null()) {
    fx.view_box = parse_view_box_field(*vb, label + ".view_box", warnings);
  }

  if (const json* bp = find_field(val, "bounds_padding"); bp != nullptr && !bp->is_null()) {
    constexpr double kMaxPad = 2048.0;
    auto valid_pad = [](double v) noexcept { return std::isfinite(v) && v >= 0.0 && v <= kMaxPad; };
    if (bp->is_number()) {
      const double n = bp->get<double>();
      if (valid_pad(n)) {
        fx.bounds_padding = {n, n, n, n};
      } else {
        warnings.push_back(label + ".bounds_padding: out of [0, 2048] range; ignored");
      }
    } else if (bp->is_array() && bp->size() == 4U && (*bp)[0].is_number() && (*bp)[1].is_number() &&
               (*bp)[2].is_number() && (*bp)[3].is_number()) {
      const std::array<double, 4> cand = {
          (*bp)[0].get<double>(), (*bp)[1].get<double>(), (*bp)[2].get<double>(),
          (*bp)[3].get<double>()};
      if (valid_pad(cand[0]) && valid_pad(cand[1]) && valid_pad(cand[2]) && valid_pad(cand[3])) {
        fx.bounds_padding = cand;
      } else {
        warnings.push_back(label + ".bounds_padding: elements out of [0, 2048] range; ignored");
      }
    } else if (bp->is_object()) {
      auto read_side = [&](const char* k, double& dst) {
        if (const json* sf = find_field(*bp, k); sf != nullptr && !sf->is_null()) {
          if (sf->is_number() && valid_pad(sf->get<double>())) {
            dst = sf->get<double>();
          } else {
            warnings.push_back(label + ".bounds_padding." + k + ": invalid padding; ignored");
          }
        }
      };
      read_side("top", fx.bounds_padding[0]);
      read_side("right", fx.bounds_padding[1]);
      read_side("bottom", fx.bounds_padding[2]);
      read_side("left", fx.bounds_padding[3]);
    } else {
      warnings.push_back(label + ".bounds_padding: must be number, [t,r,b,l], or object; ignored");
    }
  }

  if (const json* outs = find_field(val, "outputs"); outs != nullptr && !outs->is_null()) {
    if (!outs->is_array() || outs->empty() || outs->size() > 8U) {
      warnings.push_back(label + ".outputs: must be a non-empty array of 1..8 port names; using ['final']");
    } else {
      std::vector<std::string> parsed_outs;
      std::unordered_set<std::string> seen_ports;
      bool ok = true;
      for (const json& p : *outs) {
        if (!p.is_string() || !is_valid_output_port_name(p.get<std::string>()) ||
            !seen_ports.insert(p.get<std::string>()).second) {
          ok = false;
          break;
        }
        parsed_outs.push_back(p.get<std::string>());
      }
      if (ok && !parsed_outs.empty()) {
        fx.outputs = std::move(parsed_outs);
      } else {
        warnings.push_back(label + ".outputs: invalid or duplicate port names; using ['final']");
      }
    }
  }

  if (const json* parr = find_field(val, "params"); parr != nullptr && !parr->is_null()) {
    if (!parr->is_array()) {
      warnings.push_back(label + ".params: must be an array; ignored");
    } else {
      std::unordered_set<std::string> seen_pnames;
      fx.params.reserve(parr->size());
      for (std::size_t i = 0; i < parr->size(); ++i) {
        const json& pitem = (*parr)[i];
        const std::string plabel = label + ".params[" + std::to_string(i) + "]";
        if (!pitem.is_object()) {
          warnings.push_back(plabel + ": must be an object; skipped");
          continue;
        }
        const auto pname = read_string(pitem, "name");
        const auto ptype_str = read_string(pitem, "type");
        if (!pname.has_value() || pname->empty() || !ptype_str.has_value()) {
          warnings.push_back(plabel + ": missing name or type; skipped");
          continue;
        }
        if (!seen_pnames.insert(*pname).second) {
          warnings.push_back(plabel + ": duplicate param '" + *pname + "'; skipped");
          continue;
        }
        DraftInlineParamDecl decl;
        decl.name = *pname;
        const json* def_f = find_field(pitem, "default");
        if (*ptype_str == "json") {
          decl.type = core::AnimValueType::string;
          decl.is_json = true;
          decl.animatable = false;
          const std::string dumped =
              (def_f != nullptr)
                  ? def_f->dump(-1, ' ', false, json::error_handler_t::replace)
                  : std::string("null");
          decl.default_value = core::EvaluatedValue{dumped};
        } else {
          const auto parsed_t = core::parse_anim_value_type(*ptype_str);
          if (!parsed_t.has_value()) {
            warnings.push_back(plabel + ": unknown param type '" + *ptype_str + "'; skipped");
            continue;
          }
          decl.type = *parsed_t;
          if (def_f != nullptr) {
            if (auto parsed_def = detail::parse_evaluated_default_json(*def_f, *parsed_t);
                parsed_def.has_value()) {
              decl.default_value = std::move(*parsed_def);
            } else {
              warnings.push_back(plabel + ".default: mismatched default value; skipped");
              continue;
            }
          } else {
            decl.default_value = make_zero_evaluated_value(*parsed_t);
          }
          if (const json* mn = find_field(pitem, "min"); mn != nullptr && !mn->is_null()) {
            if (mn->is_number() && std::isfinite(mn->get<double>())) {
              decl.min_value = mn->get<double>();
            }
          }
          if (const json* mx = find_field(pitem, "max"); mx != nullptr && !mx->is_null()) {
            if (mx->is_number() && std::isfinite(mx->get<double>())) {
              decl.max_value = mx->get<double>();
            }
          }
          if (const json* anim = find_field(pitem, "animatable");
              anim != nullptr && !anim->is_null() && anim->is_boolean()) {
            decl.animatable = anim->get<bool>();
          }
        }
        fx.params.push_back(std::move(decl));
      }
    }
  }

  if (const auto glsl = read_string(val, "glsl"); glsl.has_value()) {
    fx.glsl = *glsl;
  }
  if (const auto ep = read_string(val, "entry_point"); ep.has_value() && !ep->empty()) {
    fx.entry_point = *ep;
  }
  if (const auto es = read_string(val, "entry_shader"); es.has_value()) {
    fx.entry_shader = *es;
  }
  if (const json* sh_obj = find_field(val, "shaders"); sh_obj != nullptr && !sh_obj->is_null()) {
    if (!sh_obj->is_object()) {
      warnings.push_back(label + ".shaders: must be an object; ignored");
    } else {
      for (auto it = sh_obj->begin(); it != sh_obj->end(); ++it) {
        if (it.key().empty()) {
          continue;
        }
        const std::string slabel = label + ".shaders['" + it.key() + "']";
        DraftInlineShaderDecl sdecl;
        if (it.value().is_string()) {
          sdecl.glsl = it.value().get<std::string>();
        } else if (it.value().is_object()) {
          if (const auto sglsl = read_string(it.value(), "glsl"); sglsl.has_value()) {
            sdecl.glsl = *sglsl;
          }
          if (const auto sep = read_string(it.value(), "entry_point");
              sep.has_value() && !sep->empty()) {
            sdecl.entry_point = *sep;
          }
          if (const json* stex = find_field(it.value(), "textures");
              stex != nullptr && !stex->is_null()) {
            sdecl.textures = parse_inline_textures_array(*stex, slabel + ".textures", warnings);
            sdecl.has_explicit_textures = stex->is_array();
          }
          if (const json* sumap = find_field(it.value(), "uniform_map");
              sumap != nullptr && !sumap->is_null()) {
            parse_inline_uniform_map(*sumap, slabel + ".uniform_map", sdecl.uniform_map, warnings);
          }
        } else {
          warnings.push_back(slabel + ": must be a GLSL string or shader object; skipped");
          continue;
        }
        fx.shaders.emplace(it.key(), std::move(sdecl));
      }
    }
  }
  if (const auto lua = read_string(val, "lua"); lua.has_value()) {
    fx.lua = *lua;
  }
  if (const auto lfn = read_string(val, "lua_function"); lfn.has_value() && !lfn->empty()) {
    fx.lua_function = *lfn;
  }
  if (const json* svgs_obj = find_field(val, "svgs");
      svgs_obj != nullptr && !svgs_obj->is_null()) {
    if (!svgs_obj->is_object()) {
      warnings.push_back(label + ".svgs: must be an object; ignored");
    } else {
      for (auto it = svgs_obj->begin(); it != svgs_obj->end(); ++it) {
        if (!it.key().empty() && it.value().is_string()) {
          fx.svgs.emplace(it.key(), it.value().get<std::string>());
        } else {
          warnings.push_back(label + ".svgs['" + it.key() + "']: must be a string; skipped");
        }
      }
    }
  }
  if (const json* tex_f = find_field(val, "textures"); tex_f != nullptr && !tex_f->is_null()) {
    fx.textures = parse_inline_textures_array(*tex_f, label + ".textures", warnings);
    fx.has_explicit_textures = tex_f->is_array();
  }
  if (const json* umap_f = find_field(val, "uniform_map");
      umap_f != nullptr && !umap_f->is_null()) {
    parse_inline_uniform_map(*umap_f, label + ".uniform_map", fx.uniform_map, warnings);
  }

  return fx;
}

void serialize_inline_effect_asset(const DraftInlineEffect& fx, json& entry) {
  entry["kind"] = "inline_effect";
  entry["effect_kind"] = inline_effect_kind_name(fx.effect_kind);
  if (fx.view_box.has_value() && fx.view_box->valid()) {
    entry["view_box"] = json::array({fx.view_box->width, fx.view_box->height});
  }
  if (fx.bounds_padding != std::array<double, 4>{0.0, 0.0, 0.0, 0.0}) {
    entry["bounds_padding"] = json::array(
        {fx.bounds_padding[0], fx.bounds_padding[1], fx.bounds_padding[2], fx.bounds_padding[3]});
  }
  if (fx.outputs != std::vector<std::string>{"final"}) {
    entry["outputs"] = fx.outputs;
  }
  if (!fx.params.empty()) {
    json parr = json::array();
    for (const DraftInlineParamDecl& p : fx.params) {
      json pitem = json::object();
      pitem["name"] = p.name;
      if (p.is_json) {
        pitem["type"] = "json";
        if (const auto* s = std::get_if<std::string>(&p.default_value); s != nullptr) {
          json parsed = json::parse(s->begin(), s->end(), nullptr, /*allow_exceptions=*/false);
          pitem["default"] = parsed.is_discarded() ? json(nullptr) : std::move(parsed);
        } else {
          pitem["default"] = nullptr;
        }
      } else {
        pitem["type"] = std::string(core::anim_value_type_name(p.type));
        pitem["default"] = detail::serialize_evaluated_default_json(p.default_value);
        if (p.min_value.has_value()) pitem["min"] = *p.min_value;
        if (p.max_value.has_value()) pitem["max"] = *p.max_value;
        if (!p.animatable) pitem["animatable"] = false;
      }
      parr.push_back(std::move(pitem));
    }
    entry["params"] = std::move(parr);
  }
  if (!fx.glsl.empty()) entry["glsl"] = fx.glsl;
  if (fx.entry_point != "frag_main") entry["entry_point"] = fx.entry_point;
  if (!fx.entry_shader.empty()) entry["entry_shader"] = fx.entry_shader;
  if (!fx.shaders.empty()) {
    json sh_out = json::object();
    for (const auto& [sname, sdecl] : fx.shaders) {
      json sobj = json::object();
      if (!sdecl.glsl.empty()) sobj["glsl"] = sdecl.glsl;
      if (sdecl.entry_point != "frag_main") sobj["entry_point"] = sdecl.entry_point;
      if (sdecl.has_explicit_textures || !sdecl.textures.empty()) {
        sobj["textures"] = serialize_inline_textures_array(sdecl.textures);
      }
      if (!sdecl.uniform_map.empty()) {
        sobj["uniform_map"] = serialize_inline_uniform_map(sdecl.uniform_map);
      }
      sh_out[sname] = std::move(sobj);
    }
    entry["shaders"] = std::move(sh_out);
  }
  if (!fx.lua.empty()) entry["lua"] = fx.lua;
  if (fx.lua_function != "eval") entry["lua_function"] = fx.lua_function;
  if (!fx.svgs.empty()) {
    json svgs_out = json::object();
    for (const auto& [k, v] : fx.svgs) {
      svgs_out[k] = v;
    }
    entry["svgs"] = std::move(svgs_out);
  }
  if (fx.has_explicit_textures || !fx.textures.empty()) {
    entry["textures"] = serialize_inline_textures_array(fx.textures);
  }
  if (!fx.uniform_map.empty()) {
    entry["uniform_map"] = serialize_inline_uniform_map(fx.uniform_map);
  }
}

// L3：assets 对象 Map（支持 "a1": "media/a.mp4" 简写、常规路径对象、内联/外部 vector 与 inline_effect）。
void parse_assets(const json& root, DraftMediaSpec& media, std::vector<std::string>& warnings) {
  const json* assets = find_field(root, "assets");
  if (assets == nullptr) {
    warnings.push_back("assets missing; treated as empty");
    return;
  }
  if (!assets->is_object()) {
    warnings.push_back("assets must be an object; treated as empty");
    return;
  }

  for (auto it = assets->begin(); it != assets->end(); ++it) {
    const std::string& id = it.key();
    const json& val = it.value();
    if (id.empty()) {
      warnings.push_back("asset: empty id; skipped");
      continue;
    }
    if (val.is_string()) {
      media.assets.emplace(id, DraftAsset{id, val.get<std::string>(), std::nullopt});
      continue;
    }
    if (val.is_object()) {
      auto read_enum_field = [&](const json& parent, const char* key, auto parser, auto& dst,
                                 const std::string& field_label) {
        if (const json* f = find_field(parent, key); f != nullptr && !f->is_null()) {
          if (f->is_string()) {
            if (auto parsed = parser(f->get<std::string>()); parsed.has_value()) {
              dst = *parsed;
            } else {
              warnings.push_back(field_label + ": unknown value; ignored");
            }
          } else {
            warnings.push_back(field_label + ": must be a string; ignored");
          }
        }
      };
      auto parse_idt_and_color_override = [&](DraftAsset& asset) {
        if (const json* idt_obj = find_field(val, "idt");
            idt_obj != nullptr && !idt_obj->is_null()) {
          if (!idt_obj->is_object()) {
            warnings.push_back("asset '" + id + "'.idt: must be an object; ignored");
          } else {
            const auto lut = read_string(*idt_obj, "lut");
            if (!lut || lut->empty()) {
              warnings.push_back("asset '" + id + "'.idt: missing or empty 'lut' path; ignored");
            } else {
              DraftAssetIdt idt;
              idt.lut_path = *lut;
              read_enum_field(*idt_obj, "output_transfer", parse_idt_transfer, idt.output_transfer,
                              "asset '" + id + "'.idt.output_transfer");
              read_enum_field(*idt_obj, "output_primaries", parse_idt_primaries,
                              idt.output_primaries, "asset '" + id + "'.idt.output_primaries");
              asset.idt = std::move(idt);
            }
          }
        }
        if (const json* co_obj = find_field(val, "color_override");
            co_obj != nullptr && !co_obj->is_null()) {
          if (!co_obj->is_object()) {
            warnings.push_back("asset '" + id + "'.color_override: must be an object; ignored");
          } else {
            DraftAssetColorOverride co;
            read_enum_field(*co_obj, "primaries", parse_idt_primaries, co.primaries,
                            "asset '" + id + "'.color_override.primaries");
            read_enum_field(*co_obj, "transfer", parse_idt_transfer, co.transfer,
                            "asset '" + id + "'.color_override.transfer");
            read_enum_field(*co_obj, "matrix", parse_color_matrix, co.matrix,
                            "asset '" + id + "'.color_override.matrix");
            read_enum_field(*co_obj, "range", parse_color_range, co.range,
                            "asset '" + id + "'.color_override.range");
            if (!co.empty()) {
              asset.color_override = co;
            }
          }
        }
      };

      const auto explicit_kind = read_string(val, "kind");
      const json* svg_field = find_field(val, "svg");
      const bool has_svg_field = (svg_field != nullptr && !svg_field->is_null());

      if (explicit_kind.has_value() && *explicit_kind == "inline_effect") {
        DraftAsset asset;
        asset.id = id;
        asset.kind = AssetKind::inline_effect;
        asset.inline_effect = parse_inline_effect_asset(val, id, warnings);
        media.assets.emplace(id, std::move(asset));
        continue;
      }

      if ((explicit_kind.has_value() && *explicit_kind == "vector") ||
          (!explicit_kind.has_value() && has_svg_field)) {
        const auto path = read_string(val, "path");
        const auto inline_svg = read_string(val, "svg");
        const bool has_valid_path = path.has_value() && !path->empty();
        const bool has_valid_svg = inline_svg.has_value() && !inline_svg->empty();
        if (!has_valid_path && !has_valid_svg) {
          warnings.push_back("asset '" + id + "': vector asset requires 'path' or non-empty 'svg'; skipped");
          continue;
        }
        DraftAsset asset;
        asset.id = id;
        asset.kind = AssetKind::vector;
        if (has_valid_svg) {
          if (has_valid_path) {
            warnings.push_back("asset '" + id +
                               "': vector asset specifies both 'path' and 'svg'; using inline 'svg'");
          }
          asset.inline_svg = *inline_svg;
        } else {
          asset.path = *path;
        }
        if (const json* vb = find_field(val, "view_box"); vb != nullptr && !vb->is_null()) {
          asset.view_box = parse_view_box_field(*vb, "asset '" + id + "'.view_box", warnings);
        }
        parse_idt_and_color_override(asset);
        media.assets.emplace(id, std::move(asset));
        continue;
      }

      const auto path = read_string(val, "path");
      if (!path) {
        warnings.push_back("asset '" + id + "': missing or invalid path; skipped");
        continue;
      }
      DraftAsset asset;
      asset.id = id;
      asset.path = *path;
      parse_idt_and_color_override(asset);
      detail::parse_asset_text_fields(val, id, asset, warnings);
      media.assets.emplace(id, std::move(asset));
      continue;
    }
    warnings.push_back("asset '" + id + "': must be a string path or object; skipped");
  }
}

// L2：纯拓扑片段解析（不含参数）。
void parse_clip(const json& clip_object, std::size_t index, const std::string& track_id,
                TrackKind track_kind, bool is_adjustment_track, std::uint32_t default_layer,
                std::unordered_set<std::string>& seen_clip_ids, DraftTrack& out_track,
                std::vector<std::string>& warnings) {
  const std::string label = "track '" + track_id + "' clip #" + std::to_string(index);

  if (!clip_object.is_object()) {
    warnings.push_back(label + ": not an object; skipped");
    return;
  }

  const auto clip_str_id = read_string(clip_object, "id");
  if (!clip_str_id || clip_str_id->empty()) {
    warnings.push_back(label + ": missing or empty id; skipped");
    return;
  }
  if (!seen_clip_ids.insert(*clip_str_id).second) {
    warnings.push_back(label + ": duplicate id '" + *clip_str_id + "'; skipped");
    return;
  }

  const auto type = read_string(clip_object, "type");
  ClipKind clip_kind = ClipKind::video;
  bool valid_type = false;
  if (type) {
    if (is_adjustment_track) {
      if (track_kind == TrackKind::video && *type == "adjustment") {
        clip_kind = ClipKind::adjustment;
        valid_type = true;
      }
    } else if (track_kind == TrackKind::video && *type == "video") {
      clip_kind = ClipKind::video;
      valid_type = true;
    } else if (track_kind == TrackKind::video && *type == "image") {
      clip_kind = ClipKind::image;
      valid_type = true;
    } else if (track_kind == TrackKind::video && *type == "generator") {
      clip_kind = ClipKind::generator;
      valid_type = true;
    } else if ((track_kind == TrackKind::video || track_kind == TrackKind::subtitle) &&
               *type == "text") {
      clip_kind = ClipKind::text;
      valid_type = true;
    } else if (track_kind == TrackKind::audio && *type == "audio") {
      clip_kind = ClipKind::audio;
      valid_type = true;
    }
  }
  if (!valid_type) {
    warnings.push_back(label + ": missing or mismatched type; skipped");
    return;
  }
  const bool is_static = (clip_kind == ClipKind::image || clip_kind == ClipKind::text ||
                          clip_kind == ClipKind::adjustment);
  const bool is_generator = (clip_kind == ClipKind::generator);

  std::string asset_id_val;
  if (const auto asset_id = read_string(clip_object, "asset"); asset_id.has_value()) {
    if (clip_kind == ClipKind::adjustment) {
      warnings.push_back(label + ": adjustment clip does not accept asset; ignored");
    } else if (is_generator && asset_id->empty()) {
      warnings.push_back(label + ": generator clip requires non-empty asset; skipped");
      return;
    } else {
      asset_id_val = *asset_id;
    }
  } else if (clip_kind != ClipKind::text && clip_kind != ClipKind::adjustment) {
    warnings.push_back(label + ": missing asset; skipped");
    return;
  }

  const json* timeline_object = find_field(clip_object, "timeline");
  if (timeline_object == nullptr || !timeline_object->is_object()) {
    warnings.push_back(label + ": timeline must be an object; skipped");
    return;
  }
  const auto start = read_int(*timeline_object, "start");
  const auto end = read_int(*timeline_object, "end");
  if (!start || !end) {
    warnings.push_back(label + ": timeline.start/end must be integers; skipped");
    return;
  }
  if (*start < 0) {
    warnings.push_back(label + ": timeline.start < 0; skipped");
    return;
  }
  if (*end <= *start) {
    warnings.push_back(label + ": timeline.end <= timeline.start; skipped");
    return;
  }

  std::int64_t source_begin = 0;
  if (!is_static) {
    const json* source_object = find_field(clip_object, "source");
    if (source_object != nullptr && !source_object->is_null()) {
      if (!source_object->is_object()) {
        warnings.push_back(label + ": source must be an object; skipped");
        return;
      }
      const auto in = read_int(*source_object, "in");
      if (!in || *in < 0) {
        warnings.push_back(label + ": source.in must be a non-negative integer; skipped");
        return;
      }
      source_begin = *in;
    } else if (!is_generator) {
      warnings.push_back(label + ": source must be an object; skipped");
      return;
    }
  }

  bool reversed = false;
  if (!is_static && find_field(clip_object, "reversed") != nullptr) {
    const auto value = read_bool(clip_object, "reversed");
    if (value) {
      reversed = *value;
    } else {
      warnings.push_back(label + ": reversed must be boolean; using false");
    }
  }

  double speed = 1.0;
  if (!is_static && find_field(clip_object, "speed") != nullptr) {
    const auto value = read_number(clip_object, "speed");
    if (!value) {
      warnings.push_back(label + ": speed must be a number; using 1.0");
    } else if (*value <= 0.0) {
      warnings.push_back(label + ": speed <= 0; using 1.0");
    } else {
      speed = *value;
    }
  }

  bool preserve_pitch = true;
  if (!is_static && !is_generator && find_field(clip_object, "preserve_pitch") != nullptr) {
    const auto value = read_bool(clip_object, "preserve_pitch");
    if (value) {
      preserve_pitch = *value;
    } else {
      warnings.push_back(label + ": preserve_pitch must be boolean; using true");
    }
  }

  std::uint32_t layer = default_layer;
  if (find_field(clip_object, "layer") != nullptr) {
    const auto value = read_int(clip_object, "layer");
    if (!value || *value < 0 ||
        static_cast<std::uint64_t>(*value) > std::numeric_limits<std::uint32_t>::max()) {
      warnings.push_back(label + ": layer must be a non-negative integer; using default");
    } else {
      layer = static_cast<std::uint32_t>(*value);
    }
  }

  bool has_audio = true;
  if (clip_kind == ClipKind::video && find_field(clip_object, "has_audio") != nullptr) {
    const auto value = read_bool(clip_object, "has_audio");
    if (value) {
      has_audio = *value;
    } else {
      warnings.push_back(label + ": has_audio must be boolean; using true");
    }
  }

  const Timestamp window_ns = ms_to_ns(*end - *start);
  const double span_value = static_cast<double>(window_ns.count()) * speed;
  if (!(span_value >= 1.0) ||
      span_value > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
    warnings.push_back(label + ": timeline window is too short for the given speed; skipped");
    return;
  }

  DraftClip clip;
  clip.id = *clip_str_id;
  clip.kind = clip_kind;
  clip.asset_id = std::move(asset_id_val);
  clip.layer = layer;
  clip.timeline_start_ms = *start;
  clip.timeline_end_ms = *end;
  clip.source_in_ms = source_begin;
  clip.speed = speed;
  clip.preserve_pitch = preserve_pitch;
  clip.reversed = reversed;
  clip.has_audio = has_audio;
  detail::parse_text_clip_fields(clip_object, label, clip, warnings);

  if (const json* effects_arr = find_field(clip_object, "effects");
      effects_arr != nullptr && !effects_arr->is_null()) {
    if (track_kind != TrackKind::video) {
      warnings.push_back(label + ": effects are only supported on video tracks; ignored");
    } else if (!effects_arr->is_array()) {
      warnings.push_back(label + ": effects must be an array; ignored");
    } else {
      std::unordered_set<std::string> seen_fx_ids;
      clip.effects.reserve(effects_arr->size());
      for (std::size_t fx_idx = 0; fx_idx < effects_arr->size(); ++fx_idx) {
        const json& fx_obj = (*effects_arr)[fx_idx];
        const std::string fx_label = label + ".effects[" + std::to_string(fx_idx) + "]";
        if (!fx_obj.is_object()) {
          warnings.push_back(fx_label + ": must be an object; skipped");
          continue;
        }
        const auto fx_id = read_string(fx_obj, "id");
        const auto fx_asset = read_string(fx_obj, "asset");
        if (!fx_id || fx_id->empty() || !fx_asset || fx_asset->empty()) {
          warnings.push_back(fx_label + ": missing non-empty id or asset; skipped");
          continue;
        }
        if (!seen_fx_ids.insert(*fx_id).second) {
          warnings.push_back(fx_label + ": duplicate effect id '" + *fx_id + "'; skipped");
          continue;
        }
        DraftClipEffect fx;
        fx.id = *fx_id;
        fx.asset_id = *fx_asset;
        const json* fx_start = find_field(fx_obj, "start");
        const json* fx_end = find_field(fx_obj, "end");
        if ((fx_start != nullptr && !fx_start->is_null()) ||
            (fx_end != nullptr && !fx_end->is_null())) {
          const auto s = read_int(fx_obj, "start");
          const auto e = read_int(fx_obj, "end");
          if (s && e && *s >= 0 && *e > *s &&
              static_cast<std::uint64_t>(*e) <= std::numeric_limits<std::uint32_t>::max()) {
            fx.start = static_cast<std::uint32_t>(*s);
            fx.end = static_cast<std::uint32_t>(*e);
          } else {
            warnings.push_back(fx_label + ": invalid span [start, end); ignored");
          }
        }
        clip.effects.push_back(std::move(fx));
      }
    }
  }

  out_track.clips.push_back(std::move(clip));
}

void parse_transitions(const json& track_obj, const std::string& track_id, TrackKind track_kind,
                       std::unordered_set<std::string>& seen_transition_ids, DraftTrack& out_track,
                       std::vector<std::string>& warnings) {
  const json* transitions = find_field(track_obj, "transitions");
  if (transitions == nullptr) {
    return;
  }
  if (track_kind != TrackKind::video) {
    warnings.push_back("track '" + track_id +
                       "': transitions are only supported on video tracks; ignored");
    return;
  }
  if (!transitions->is_array()) {
    warnings.push_back("track '" + track_id + "': transitions must be an array; ignored");
    return;
  }

  out_track.transitions.reserve(transitions->size());
  for (std::size_t idx = 0; idx < transitions->size(); ++idx) {
    const json& item = (*transitions)[idx];
    const std::string label =
        "track '" + track_id + "' transition #" + std::to_string(idx);
    if (!item.is_object()) {
      warnings.push_back(label + ": not an object; skipped");
      continue;
    }

    const auto id = read_string(item, "id");
    if (!id || id->empty()) {
      warnings.push_back(label + ": missing or empty id; skipped");
      continue;
    }
    if (!seen_transition_ids.insert(*id).second) {
      warnings.push_back(label + ": duplicate id '" + *id + "'; skipped");
      continue;
    }

    const auto from_clip = read_string(item, "from_clip");
    const auto to_clip = read_string(item, "to_clip");
    if (!from_clip || from_clip->empty() || !to_clip || to_clip->empty()) {
      warnings.push_back(label + ": missing from_clip or to_clip; skipped");
      continue;
    }
    if (*from_clip == *to_clip) {
      warnings.push_back(label + ": from_clip and to_clip must differ; skipped");
      continue;
    }

    const auto duration = read_int(item, "duration");
    if (!duration || *duration <= 0) {
      warnings.push_back(label + ": duration must be a positive integer; skipped");
      continue;
    }

    std::string asset_id;
    if (const json* asset_field = find_field(item, "asset");
        asset_field != nullptr && !asset_field->is_null()) {
      if (asset_field->is_string()) {
        asset_id = asset_field->get<std::string>();
      } else {
        warnings.push_back(label + ": asset must be a string; falling back to hard_cut");
      }
    }

    double alignment = 0.5;
    if (const json* align_field = find_field(item, "alignment");
        align_field != nullptr && !align_field->is_null()) {
      if (align_field->is_number()) {
        const double raw = align_field->get<double>();
        if (!std::isfinite(raw)) {
          warnings.push_back(label + ": alignment must be finite; using 0.5");
        } else {
          if (raw < 0.0 || raw > 1.0) {
            warnings.push_back(label + ": alignment out of [0, 1]; clamped");
          }
          alignment = std::clamp(raw, 0.0, 1.0);
        }
      } else {
        warnings.push_back(label + ": alignment must be a number; using 0.5");
      }
    }

    TransitionLayout layout = TransitionLayout::handle;
    if (const json* layout_field = find_field(item, "layout");
        layout_field != nullptr && !layout_field->is_null()) {
      if (layout_field->is_string()) {
        if (const auto parsed = parse_transition_layout(layout_field->get<std::string>());
            parsed.has_value()) {
          layout = *parsed;
        } else {
          warnings.push_back(label + ": unknown layout; using handle");
        }
      } else {
        warnings.push_back(label + ": layout must be a string; using handle");
      }
    }

    core::EdgeOverflowPolicy overflow = core::EdgeOverflowPolicy::freeze_edge;
    if (const json* ov_field = find_field(item, "overflow");
        ov_field != nullptr && !ov_field->is_null()) {
      if (ov_field->is_string()) {
        if (const auto parsed = parse_overflow_policy(ov_field->get<std::string>());
            parsed.has_value()) {
          overflow = *parsed;
        } else {
          warnings.push_back(label + ": unknown overflow policy; using freeze_edge");
        }
      } else {
        warnings.push_back(label + ": overflow must be a string; using freeze_edge");
      }
    }

    DraftTransition tr;
    tr.id = *id;
    tr.from_clip = *from_clip;
    tr.to_clip = *to_clip;
    tr.asset_id = std::move(asset_id);
    tr.duration_ms = *duration;
    tr.alignment = alignment;
    tr.layout = layout;
    tr.overflow = overflow;
    out_track.transitions.push_back(std::move(tr));
  }
  out_track.normalize_transitions();
}

void parse_tracks(const json& root, DraftTopology& topology, std::vector<std::string>& warnings) {
  const json* tracks = find_field(root, "tracks");
  if (tracks == nullptr || !tracks->is_array()) {
    return;
  }

  topology.tracks.reserve(tracks->size());
  std::unordered_set<std::string> seen_track_ids;
  std::unordered_set<std::string> seen_transition_ids;
  for (std::size_t index = 0; index < tracks->size(); ++index) {
    const json& track_obj = (*tracks)[index];
    const std::string label = "track #" + std::to_string(index);
    if (!track_obj.is_object()) {
      warnings.push_back(label + ": not an object; skipped");
      continue;
    }
    const auto id = read_string(track_obj, "id");
    if (!id || id->empty()) {
      warnings.push_back(label + ": missing or empty id; skipped");
      continue;
    }
    if (!seen_track_ids.insert(*id).second) {
      warnings.push_back("track '" + *id + "': duplicate id; skipped");
      continue;
    }
    const auto kind = read_string(track_obj, "kind");
    DraftTrack track;
    track.id = *id;
    if (kind && *kind == "video") {
      track.kind = TrackKind::video;
    } else if (kind && *kind == "audio") {
      track.kind = TrackKind::audio;
    } else if (kind && *kind == "subtitle") {
      track.kind = TrackKind::subtitle;
    } else {
      warnings.push_back("track '" + *id + "': unknown kind; skipped");
      continue;
    }
    detail::parse_subtitle_track_fields(track_obj, track.id, track, warnings);

    if (const json* guide_f = find_field(track_obj, "guide");
        guide_f != nullptr && !guide_f->is_null()) {
      if (track.kind != TrackKind::video) {
        warnings.push_back("track '" + track.id +
                           "': guide is only supported on video tracks; ignored");
      } else if (guide_f->is_boolean()) {
        track.is_guide = guide_f->get<bool>();
      } else {
        warnings.push_back("track '" + track.id + "': guide must be boolean; using false");
      }
    }

    if (const json* adj_f = find_field(track_obj, "adjustment");
        adj_f != nullptr && !adj_f->is_null()) {
      if (track.kind != TrackKind::video) {
        warnings.push_back("track '" + track.id +
                           "': adjustment is only supported on video tracks; ignored");
      } else if (adj_f->is_boolean()) {
        track.is_adjustment = adj_f->get<bool>();
      } else {
        warnings.push_back("track '" + track.id + "': adjustment must be boolean; using false");
      }
    }

    if (track.is_guide && track.is_adjustment) {
      warnings.push_back("track '" + track.id +
                         "': guide and adjustment are mutually exclusive; ignoring guide");
      track.is_guide = false;
    }

    if (const json* track_fx = find_field(track_obj, "effects");
        track_fx != nullptr && !track_fx->is_null()) {
      if (track.kind != TrackKind::video || !track.is_adjustment) {
        warnings.push_back("track '" + track.id +
                           "': effects are only supported on adjustment video tracks; ignored");
      } else if (!track_fx->is_array()) {
        warnings.push_back("track '" + track.id + "': effects must be an array; ignored");
      } else {
        std::unordered_set<std::string> seen_fx_ids;
        track.effects.reserve(track_fx->size());
        for (std::size_t fx_idx = 0; fx_idx < track_fx->size(); ++fx_idx) {
          const json& fx_obj = (*track_fx)[fx_idx];
          const std::string fx_label =
              "track '" + track.id + "'.effects[" + std::to_string(fx_idx) + "]";
          if (!fx_obj.is_object()) {
            warnings.push_back(fx_label + ": must be an object; skipped");
            continue;
          }
          const auto fx_id = read_string(fx_obj, "id");
          const auto fx_asset = read_string(fx_obj, "asset");
          if (!fx_id || fx_id->empty() || !fx_asset || fx_asset->empty()) {
            warnings.push_back(fx_label + ": missing non-empty id or asset; skipped");
            continue;
          }
          if (!seen_fx_ids.insert(*fx_id).second) {
            warnings.push_back(fx_label + ": duplicate effect id '" + *fx_id + "'; skipped");
            continue;
          }
          if (find_field(fx_obj, "start") != nullptr || find_field(fx_obj, "end") != nullptr) {
            warnings.push_back(fx_label +
                               ": invalid span [start, end) on track effect; ignored");
          }
          DraftClipEffect fx;
          fx.id = *fx_id;
          fx.asset_id = *fx_asset;
          track.effects.push_back(std::move(fx));
        }
      }
    }

    if (const json* matte_f = find_field(track_obj, "matte");
        matte_f != nullptr && !matte_f->is_null()) {
      const std::string matte_label = "track '" + track.id + "'.matte";
      if (track.kind != TrackKind::video) {
        warnings.push_back(matte_label + ": only supported on video tracks; ignored");
      } else if (track.is_adjustment) {
        warnings.push_back(matte_label + ": not supported on adjustment tracks; ignored");
      } else if (!matte_f->is_object()) {
        warnings.push_back(matte_label + ": must be an object; ignored");
      } else {
        const auto matte_track = read_string(*matte_f, "track");
        const auto matte_from_fx = read_string(*matte_f, "from_effect");
        const bool has_track = matte_track.has_value() && !matte_track->empty();
        const bool has_from_fx = matte_from_fx.has_value() && !matte_from_fx->empty();
        if (has_track == has_from_fx) {
          warnings.push_back(matte_label +
                             ": must specify exactly one of non-empty 'track' or 'from_effect'; ignored");
        } else {
          DraftTrackMatte matte;
          if (has_track) {
            matte.track_id = *matte_track;
          } else {
            matte.from_effect_id = *matte_from_fx;
          }
          if (const json* mode_f = find_field(*matte_f, "mode");
              mode_f != nullptr && !mode_f->is_null()) {
            if (mode_f->is_string()) {
              if (const auto parsed_mode = parse_mask_mode(mode_f->get<std::string>());
                  parsed_mode.has_value()) {
                matte.mode = *parsed_mode;
              } else {
                warnings.push_back(matte_label + ".mode: unknown mask mode; using alpha");
              }
            } else {
              warnings.push_back(matte_label + ".mode: must be a string; using alpha");
            }
          }
          if (const json* port_f = find_field(*matte_f, "port");
              port_f != nullptr && !port_f->is_null()) {
            if (port_f->is_string() && !port_f->get<std::string>().empty()) {
              matte.port_name = port_f->get<std::string>();
              matte.port = 0;
            } else if (const auto port_val = read_int(*matte_f, "port");
                       port_val && *port_val >= 0 && *port_val <= 255) {
              matte.port = static_cast<core::PortIndex>(*port_val);
              matte.port_name.clear();
            } else {
              warnings.push_back(
                  matte_label +
                  ".port: must be an integer in [0, 255] or non-empty port name string; using 0");
            }
          }
          track.matte = std::move(matte);
        }
      }
    }

    const json* clips = find_field(track_obj, "clips");
    if (clips != nullptr) {
      if (!clips->is_array()) {
        warnings.push_back("track '" + track.id + "': clips must be an array; ignored");
      } else {
        std::unordered_set<std::string> seen_clip_ids;
        track.clips.reserve(clips->size());
        const std::uint32_t default_layer =
            (track.kind == TrackKind::video) ? static_cast<std::uint32_t>(index) : 0U;
        for (std::size_t c_idx = 0; c_idx < clips->size(); ++c_idx) {
          parse_clip((*clips)[c_idx], c_idx, track.id, track.kind, track.is_adjustment,
                     default_layer, seen_clip_ids, track, warnings);
        }
        track.normalize_clips();
      }
    }
    parse_transitions(track_obj, track.id, track.kind, seen_transition_ids, track, warnings);
    topology.tracks.push_back(std::move(track));
  }
}

// ---------- L1：顶层 params 对象解析与 RFC 7396 Merge Patch ----------

void apply_track_params_obj(const std::string& track_id, const json& obj, DraftParams& target,
                            std::vector<std::string>* warnings) {
  if (obj.is_null()) {
    target.set_track_params(track_id, DraftTrackParams{});
    return;
  }
  if (!obj.is_object()) {
    push_warning(warnings, "params.tracks['" + track_id + "']: must be an object; ignored");
    return;
  }

  DraftTrackParams tp = target.track_params(track_id);
  if (const json* vol = find_field(obj, "volume"); vol != nullptr) {
    if (auto parsed = parse_anim_double(*vol, 1.0, /*clamp_non_negative=*/true,
                                        "params.tracks['" + track_id + "'].volume", warnings);
        parsed.has_value()) {
      tp.volume = std::move(*parsed);
    }
  }
  if (const json* mute = find_field(obj, "mute"); mute != nullptr) {
    if (mute->is_null()) {
      tp.mute = false;
    } else if (mute->is_boolean()) {
      tp.mute = mute->get<bool>();
    } else {
      push_warning(warnings, "params.tracks['" + track_id + "'].mute: must be a boolean; ignored");
    }
  }
  const std::string tp_label = "params.tracks['" + track_id + "']";
  if (const json* ts = find_field(obj, "text_style"); ts != nullptr) {
    detail::apply_text_style_params_obj(*ts, tp_label, tp.text_style, warnings);
  }
  if (const json* sp = find_field(obj, "subtitle_position"); sp != nullptr) {
    detail::apply_subtitle_position_obj(*sp, tp_label, tp.subtitle_position, warnings);
  }
  target.set_track_params(track_id, tp);
}

void apply_vector_node_style_obj(const json& obj, const std::string& label,
                                 DraftVectorNodeStyle& dst, std::vector<std::string>* warnings) {
  if (obj.is_null()) {
    dst = DraftVectorNodeStyle{};
    return;
  }
  if (!obj.is_object()) {
    push_warning(warnings, label + ": must be an object; ignored");
    return;
  }
  if (const json* f = find_field(obj, "fill"); f != nullptr) {
    if (f->is_null()) {
      dst.fill.reset();
    } else if (auto parsed = detail::parse_anim_color(*f, label + ".fill", warnings);
               parsed.has_value()) {
      dst.fill = std::move(*parsed);
    }
  }
  if (const json* f = find_field(obj, "stroke"); f != nullptr) {
    if (f->is_null()) {
      dst.stroke.reset();
    } else if (auto parsed = detail::parse_anim_color(*f, label + ".stroke", warnings);
               parsed.has_value()) {
      dst.stroke = std::move(*parsed);
    }
  }
  if (const json* f = find_field(obj, "stroke_width"); f != nullptr) {
    if (f->is_null()) {
      dst.stroke_width.reset();
    } else if (auto parsed =
                   parse_anim_double(*f, 1.0, /*clamp_non_negative=*/true,
                                     label + ".stroke_width", warnings);
               parsed.has_value()) {
      dst.stroke_width = std::move(*parsed);
    }
  }
  if (const json* f = find_field(obj, "opacity"); f != nullptr) {
    if (f->is_null()) {
      dst.opacity.reset();
    } else if (auto parsed =
                   parse_anim_double(*f, 1.0, /*clamp_non_negative=*/true,
                                     label + ".opacity", warnings);
               parsed.has_value()) {
      dst.opacity = std::move(*parsed);
    }
  }
  if (const json* f = find_field(obj, "visible"); f != nullptr) {
    if (f->is_null()) {
      dst.visible.reset();
    } else if (f->is_boolean()) {
      dst.visible = f->get<bool>();
    } else {
      push_warning(warnings, label + ".visible: must be a boolean; ignored");
    }
  }
}

json serialize_vector_node_style(const DraftVectorNodeStyle& ns) {
  json out = json::object();
  if (ns.fill.has_value()) out["fill"] = detail::serialize_anim_color(*ns.fill);
  if (ns.stroke.has_value()) out["stroke"] = detail::serialize_anim_color(*ns.stroke);
  if (ns.stroke_width.has_value()) out["stroke_width"] = serialize_anim_double(*ns.stroke_width);
  if (ns.opacity.has_value()) out["opacity"] = serialize_anim_double(*ns.opacity);
  if (ns.visible.has_value()) out["visible"] = *ns.visible;
  return out;
}

void apply_vector_style_obj(const json& obj, const std::string& label, DraftVectorStyle& dst,
                            std::vector<std::string>* warnings) {
  const std::string vs_label = label + ".vector_style";
  if (obj.is_null()) {
    dst = DraftVectorStyle{};
    return;
  }
  if (!obj.is_object()) {
    push_warning(warnings, vs_label + ": must be an object; ignored");
    return;
  }

  auto read_trim = [&](const char* key, double def, core::AnimTrack<double>& track) {
    if (const json* f = find_field(obj, key); f != nullptr) {
      if (auto parsed =
              parse_anim_double(*f, def, /*clamp_non_negative=*/false, vs_label + "." + key,
                                warnings);
          parsed.has_value()) {
        track = std::move(*parsed);
      }
    }
  };
  read_trim("trim_start", 0.0, dst.trim_start);
  read_trim("trim_end", 1.0, dst.trim_end);
  read_trim("trim_offset", 0.0, dst.trim_offset);

  // 支持顶层简写 fill/stroke/stroke_width/opacity/visible 合入 global，显式 global 字段随后合并。
  apply_vector_node_style_obj(obj, vs_label, dst.global, warnings);
  if (const json* gf = find_field(obj, "global"); gf != nullptr) {
    apply_vector_node_style_obj(*gf, vs_label + ".global", dst.global, warnings);
  }

  auto apply_override_entry = [&](const std::string& raw_key, const json& val_obj,
                                  const std::string& entry_label) {
    if (raw_key.empty()) {
      push_warning(warnings, entry_label + ": empty selector; skipped");
      return;
    }
    const std::string norm_key = (raw_key[0] == '#') ? raw_key : ("#" + raw_key);
    if (norm_key.size() <= 1U) {
      push_warning(warnings, entry_label + ": empty '#id' selector; skipped");
      return;
    }
    if (val_obj.is_null()) {
      dst.overrides.erase(norm_key);
      return;
    }
    DraftVectorNodeStyle cur{};
    if (const auto it = dst.overrides.find(norm_key); it != dst.overrides.end()) {
      cur = it->second;
    }
    apply_vector_node_style_obj(val_obj, entry_label, cur, warnings);
    if (cur.empty()) {
      dst.overrides.erase(norm_key);
    } else {
      dst.overrides.insert_or_assign(norm_key, std::move(cur));
    }
  };

  for (auto it = obj.begin(); it != obj.end(); ++it) {
    if (!it.key().empty() && it.key()[0] == '#') {
      apply_override_entry(it.key(), it.value(), vs_label + "['" + it.key() + "']");
    }
  }
  if (const json* ov_f = find_field(obj, "overrides"); ov_f != nullptr) {
    if (ov_f->is_null()) {
      dst.overrides.clear();
    } else if (!ov_f->is_object()) {
      push_warning(warnings, vs_label + ".overrides: must be an object; ignored");
    } else {
      for (auto it = ov_f->begin(); it != ov_f->end(); ++it) {
        apply_override_entry(it.key(), it.value(), vs_label + ".overrides['" + it.key() + "']");
      }
    }
  }
  dst.canonicalize();
}

void serialize_vector_style(const DraftVectorStyle& vs, json& out_entry) {
  json vs_obj = json::object();
  if (vs.trim_start != core::AnimTrack<double>(0.0)) {
    vs_obj["trim_start"] = serialize_anim_double(vs.trim_start);
  }
  if (vs.trim_end != core::AnimTrack<double>(1.0)) {
    vs_obj["trim_end"] = serialize_anim_double(vs.trim_end);
  }
  if (vs.trim_offset != core::AnimTrack<double>(0.0)) {
    vs_obj["trim_offset"] = serialize_anim_double(vs.trim_offset);
  }
  if (!vs.global.empty()) {
    vs_obj["global"] = serialize_vector_node_style(vs.global);
  }
  if (!vs.overrides.empty()) {
    json ov_obj = json::object();
    for (const auto& [sel, ns] : vs.overrides) {
      if (!ns.empty()) {
        ov_obj[sel] = serialize_vector_node_style(ns);
      }
    }
    if (!ov_obj.empty()) {
      vs_obj["overrides"] = std::move(ov_obj);
    }
  }
  if (!vs_obj.empty()) {
    out_entry["vector_style"] = std::move(vs_obj);
  }
}

void apply_clip_params_obj(const std::string& track_id, TrackKind track_kind,
                           const std::string& clip_id, ClipKind clip_kind, const json& obj,
                           DraftParams& target, std::vector<std::string>* warnings) {
  const std::string label = "params.clips['" + clip_id + "']";
  if (obj.is_null()) {
    target.set_clip_params(track_id, clip_id, DraftClipParams{});
    return;
  }
  if (!obj.is_object()) {
    push_warning(warnings, label + ": must be an object; ignored");
    return;
  }

  DraftClipParams cp = target.clip_params(track_id, clip_id);
  const bool is_video_track = (track_kind == TrackKind::video || track_kind == TrackKind::subtitle);
  const bool is_image = (clip_kind == ClipKind::image || clip_kind == ClipKind::text ||
                         clip_kind == ClipKind::adjustment || clip_kind == ClipKind::generator);

  // 扁平几何变换字段（支持标量或关键帧曲线）：仅视频轨生效。
  const auto read_anim_field = [&](const char* key, double default_val,
                                   core::AnimTrack<double>& dst) {
    const json* field = find_field(obj, key);
    if (field == nullptr) {
      return;
    }
    if (!is_video_track) {
      push_warning(warnings, label + "." + key + ": transform on audio clip ignored");
      return;
    }
    if (auto parsed = parse_anim_double(*field, default_val, /*clamp_non_negative=*/false,
                                        label + "." + key, warnings);
        parsed.has_value()) {
      dst = std::move(*parsed);
    }
  };

  // scale 等比语法糖（标量或关键帧）先展开到 scale_x / scale_y，显式单轴随后可覆盖。
  if (const json* scale = find_field(obj, "scale"); scale != nullptr) {
    if (!is_video_track) {
      push_warning(warnings, label + ".scale: transform on audio clip ignored");
    } else if (auto parsed = parse_anim_double(*scale, 1.0, /*clamp_non_negative=*/false,
                                               label + ".scale", warnings);
               parsed.has_value()) {
      cp.transform.scale_x = *parsed;
      cp.transform.scale_y = std::move(*parsed);
    }
  }
  read_anim_field("scale_x", 1.0, cp.transform.scale_x);
  read_anim_field("scale_y", 1.0, cp.transform.scale_y);
  read_anim_field("x", 0.0, cp.transform.translate_x);
  read_anim_field("y", 0.0, cp.transform.translate_y);
  read_anim_field("rotation", 0.0, cp.transform.rotation_deg);
  read_anim_field("anchor_x", 0.5, cp.transform.anchor_x);
  read_anim_field("anchor_y", 0.5, cp.transform.anchor_y);
  auto read_bool_field = [&](const char* key, bool& dst) {
    if (const json* v = find_field(obj, key); v != nullptr) {
      if (v->is_null()) {
        dst = false;
      } else if (v->is_boolean()) {
        dst = v->get<bool>();
      } else {
        push_warning(warnings, label + "." + key + ": must be a boolean; ignored");
      }
    }
  };
  read_bool_field("flip_x", cp.transform.flip_x);
  read_bool_field("flip_y", cp.transform.flip_y);
  read_anim_field("opacity", 1.0, cp.opacity);
  read_anim_field("crop_left", 0.0, cp.crop_left);
  read_anim_field("crop_top", 0.0, cp.crop_top);
  read_anim_field("crop_right", 0.0, cp.crop_right);
  read_anim_field("crop_bottom", 0.0, cp.crop_bottom);
  if (const json* bm = find_field(obj, "blend_mode"); bm != nullptr) {
    if (!is_video_track) {
      push_warning(warnings, label + ".blend_mode: blend_mode on audio clip ignored");
    } else if (bm->is_null()) {
      cp.blend_mode = core::BlendMode::source_over;
    } else if (bm->is_string()) {
      if (const auto parsed = parse_blend_mode(bm->get<std::string>()); parsed.has_value()) {
        cp.blend_mode = *parsed;
      } else {
        push_warning(warnings, label + ".blend_mode: unknown blend mode; ignored");
      }
    } else {
      push_warning(warnings, label + ".blend_mode: must be a string; ignored");
    }
  }

  if (const json* sm = find_field(obj, "sizing_mode"); sm != nullptr) {
    if (!is_video_track) {
      push_warning(warnings, label + ".sizing_mode: sizing_mode on audio clip ignored");
    } else if (sm->is_null()) {
      cp.sizing_mode.reset();
    } else if (sm->is_string()) {
      if (const auto parsed = parse_sizing_mode(sm->get<std::string>()); parsed.has_value()) {
        cp.sizing_mode = parsed;
      } else {
        push_warning(warnings, label + ".sizing_mode: unknown sizing mode; ignored");
      }
    } else {
      push_warning(warnings, label + ".sizing_mode: must be a string; ignored");
    }
  }

  // 音频参数：仅非静态图片生效。
  if (!is_image) {
    if (const json* vol = find_field(obj, "volume"); vol != nullptr) {
      if (auto parsed = parse_anim_double(*vol, 1.0, /*clamp_non_negative=*/true,
                                          label + ".volume", warnings);
          parsed.has_value()) {
        cp.volume = std::move(*parsed);
      }
    }
    if (const json* mute = find_field(obj, "mute"); mute != nullptr) {
      if (mute->is_null()) {
        cp.mute = false;
      } else if (mute->is_boolean()) {
        cp.mute = mute->get<bool>();
      } else {
        push_warning(warnings, label + ".mute: must be a boolean; ignored");
      }
    }
    if (const json* fi = find_field(obj, "fade_in"); fi != nullptr) {
      if (fi->is_null()) {
        cp.fade_in_ms = 0;
      } else if (const auto ms = read_int(obj, "fade_in"); ms && *ms >= 0) {
        cp.fade_in_ms = *ms;
      } else {
        push_warning(warnings, label + ".fade_in: must be a non-negative integer; ignored");
      }
    }
    if (const json* fo = find_field(obj, "fade_out"); fo != nullptr) {
      if (fo->is_null()) {
        cp.fade_out_ms = 0;
      } else if (const auto ms = read_int(obj, "fade_out"); ms && *ms >= 0) {
        cp.fade_out_ms = *ms;
      } else {
        push_warning(warnings, label + ".fade_out: must be a non-negative integer; ignored");
      }
    }
  }

  if (const json* ts = find_field(obj, "text_style"); ts != nullptr) {
    if (clip_kind != ClipKind::text) {
      push_warning(warnings, label + ".text_style: only supported on text clips; ignored");
    } else {
      detail::apply_text_style_override_obj(*ts, label, cp.text_style, warnings);
    }
  }

  if (const json* vs = find_field(obj, "vector_style"); vs != nullptr) {
    if (!is_video_track) {
      push_warning(warnings, label + ".vector_style: vector_style on audio clip ignored");
    } else {
      apply_vector_style_obj(*vs, label, cp.vector_style, warnings);
    }
  }

  if (const json* args = find_field(obj, "args"); args != nullptr) {
    if (!is_video_track) {
      push_warning(warnings, label + ".args: args on audio clip ignored");
    } else if (args->is_null()) {
      cp.args.clear();
      cp.json_arg_keys.clear();
    } else if (!args->is_object()) {
      push_warning(warnings, label + ".args: must be an object; ignored");
    } else {
      detail::apply_args_with_json_support(*args, label, cp.args, cp.json_arg_keys, warnings);
    }
  }

  target.set_clip_params(track_id, clip_id, std::move(cp));
}

void apply_effect_params_obj(const std::string& effect_id, const json& obj, DraftParams& target,
                             std::vector<std::string>* warnings) {
  const std::string label = "params.effects['" + effect_id + "']";
  if (obj.is_null()) {
    target.set_effect_params(effect_id, DraftEffectParams{});
    return;
  }
  if (!obj.is_object()) {
    push_warning(warnings, label + ": must be an object; ignored");
    return;
  }

  DraftEffectParams ep = target.effect_params(effect_id);
  if (const json* bypass = find_field(obj, "bypass"); bypass != nullptr) {
    if (bypass->is_null()) {
      ep.bypass = false;
    } else if (bypass->is_boolean()) {
      ep.bypass = bypass->get<bool>();
    } else {
      push_warning(warnings, label + ".bypass: must be a boolean; ignored");
    }
  }
  if (const json* args = find_field(obj, "args"); args != nullptr) {
    if (args->is_null()) {
      ep.args.clear();
      ep.json_arg_keys.clear();
    } else if (!args->is_object()) {
      push_warning(warnings, label + ".args: must be an object; ignored");
    } else {
      detail::apply_args_with_json_support(*args, label, ep.args, ep.json_arg_keys, warnings);
    }
  }
  target.set_effect_params(effect_id, std::move(ep));
}

void apply_params_object(const json& params_obj, const DraftTopology& topology,
                         DraftParams& target, std::vector<std::string>* warnings) {
  // 预建轨道与片段查找表（孤儿 key 静默忽略）。
  std::unordered_set<std::string> valid_tracks;
  std::unordered_set<std::string> valid_effects;
  struct ClipTarget {
    std::string track_id;
    TrackKind track_kind = TrackKind::video;
    std::string clip_id;
    ClipKind clip_kind = ClipKind::video;
  };
  std::unordered_map<std::string, std::vector<ClipTarget>> by_clip_id;
  std::unordered_map<std::string, ClipTarget> by_scoped_key;

  for (const DraftTrack& track : topology.tracks) {
    valid_tracks.insert(track.id);
    for (const DraftClip& clip : track.clips) {
      ClipTarget t{track.id, track.kind, clip.id, clip.kind};
      by_clip_id[clip.id].push_back(t);
      by_scoped_key.emplace(track.id + "/" + clip.id, std::move(t));
      for (const DraftClipEffect& fx : clip.effects) {
        if (!fx.id.empty()) {
          valid_effects.insert(fx.id);
        }
      }
    }
    for (const DraftTransition& tr : track.transitions) {
      if (!tr.id.empty()) {
        valid_effects.insert(tr.id);
      }
    }
    for (const DraftClipEffect& fx : track.effects) {
      if (!fx.id.empty()) {
        valid_effects.insert(fx.id);
      }
    }
  }

  if (const json* tracks_params = find_field(params_obj, "tracks"); tracks_params != nullptr) {
    if (tracks_params->is_null()) {
      target.tracks.clear();
    } else if (!tracks_params->is_object()) {
      push_warning(warnings, "params.tracks: must be an object; ignored");
    } else {
      for (auto it = tracks_params->begin(); it != tracks_params->end(); ++it) {
        if (valid_tracks.count(it.key()) == 0U) {
          continue;  // 孤儿 key 静默忽略
        }
        apply_track_params_obj(it.key(), it.value(), target, warnings);
      }
    }
  }

  if (const json* clips_params = find_field(params_obj, "clips"); clips_params != nullptr) {
    if (clips_params->is_null()) {
      target.clips.clear();
    } else if (!clips_params->is_object()) {
      push_warning(warnings, "params.clips: must be an object; ignored");
    } else {
      for (auto it = clips_params->begin(); it != clips_params->end(); ++it) {
        const std::string& key = it.key();
        // 优先匹配显式 "track_id/clip_id" 作用域键，其次匹配扁平 "clip_id"。
        if (const auto scoped_it = by_scoped_key.find(key); scoped_it != by_scoped_key.end()) {
          const ClipTarget& ct = scoped_it->second;
          apply_clip_params_obj(ct.track_id, ct.track_kind, ct.clip_id, ct.clip_kind, it.value(),
                                target, warnings);
          continue;
        }
        if (const auto clip_it = by_clip_id.find(key); clip_it != by_clip_id.end()) {
          for (const ClipTarget& ct : clip_it->second) {
            apply_clip_params_obj(ct.track_id, ct.track_kind, ct.clip_id, ct.clip_kind, it.value(),
                                  target, warnings);
          }
        }
        // 孤儿 key 静默忽略
      }
    }
  }

  if (const json* effects_params = find_field(params_obj, "effects"); effects_params != nullptr) {
    if (effects_params->is_null()) {
      target.effects.clear();
    } else if (!effects_params->is_object()) {
      push_warning(warnings, "params.effects: must be an object; ignored");
    } else {
      for (auto it = effects_params->begin(); it != effects_params->end(); ++it) {
        if (valid_effects.count(it.key()) == 0U) {
          continue;  // 孤儿 key 静默忽略
        }
        apply_effect_params_obj(it.key(), it.value(), target, warnings);
      }
    }
  }
}

}  // namespace

// ---------- parse_draft / apply_params_patch / serialize_draft ----------

Expected<ParseResult> parse_draft(std::string_view text) {
  const json root = json::parse(text.begin(), text.end(), nullptr, false);
  if (root.is_discarded() || !root.is_object()) {
    return ErrorCode::invalid_argument;
  }

  const json* canvas_object = find_field(root, "canvas");
  if (canvas_object == nullptr || !canvas_object->is_object()) {
    return ErrorCode::invalid_argument;
  }
  std::uint32_t canvas_w = 0U;
  std::uint32_t canvas_h = 0U;
  const auto width = read_int(*canvas_object, "width");
  const auto height = read_int(*canvas_object, "height");
  if (width && height) {
    if (*width <= 0 || *height <= 0 ||
        static_cast<std::uint64_t>(*width) > std::numeric_limits<std::uint32_t>::max() ||
        static_cast<std::uint64_t>(*height) > std::numeric_limits<std::uint32_t>::max()) {
      return ErrorCode::invalid_argument;
    }
    canvas_w = static_cast<std::uint32_t>(*width);
    canvas_h = static_cast<std::uint32_t>(*height);
  } else if (const auto preset_str = read_string(*canvas_object, "preset"); preset_str.has_value()) {
    // 语义化画布快捷写法：{"preset": "1080p", "aspect": "9:16"}，解析期展开为精确偶数宽高。
    std::string p_lower(*preset_str);
    for (char& ch : p_lower) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    std::uint32_t short_edge = 0U;
    if (p_lower == "480p") {
      short_edge = 480U;
    } else if (p_lower == "720p") {
      short_edge = 720U;
    } else if (p_lower == "1080p") {
      short_edge = 1080U;
    } else if (p_lower == "1440p" || p_lower == "2k") {
      short_edge = 1440U;
    } else if (p_lower == "2160p" || p_lower == "4k") {
      short_edge = 2160U;
    } else {
      return ErrorCode::invalid_argument;
    }
    double ar_w = 16.0;
    double ar_h = 9.0;
    if (const auto aspect_str = read_string(*canvas_object, "aspect");
        aspect_str.has_value() && !aspect_str->empty()) {
      const std::size_t colon = aspect_str->find(':');
      if (colon == std::string::npos || colon == 0U || colon + 1U >= aspect_str->size()) {
        return ErrorCode::invalid_argument;
      }
      const std::string_view aspect_sv(*aspect_str);
      if (!parse_positive_finite_double(aspect_sv.substr(0U, colon), ar_w) ||
          !parse_positive_finite_double(aspect_sv.substr(colon + 1U), ar_h)) {
        return ErrorCode::invalid_argument;
      }
    }
    auto round_even = [](double v) -> std::uint32_t {
      constexpr std::uint32_t kMaxPresetCanvasDim = 16384U;
      const double clamped = std::isfinite(v)
                                 ? std::clamp(v, 2.0, static_cast<double>(kMaxPresetCanvasDim))
                                 : static_cast<double>(kMaxPresetCanvasDim);
      const auto n = static_cast<std::uint32_t>(std::llround(clamped));
      const std::uint32_t even = std::max<std::uint32_t>(2U, (n + 1U) & ~1U);
      return std::min(even, kMaxPresetCanvasDim);
    };
    if (ar_w >= ar_h) {
      canvas_h = short_edge;
      canvas_w = round_even(static_cast<double>(short_edge) * ar_w / ar_h);
    } else {
      canvas_w = short_edge;
      canvas_h = round_even(static_cast<double>(short_edge) * ar_h / ar_w);
    }
  } else {
    return ErrorCode::invalid_argument;
  }

  const json* tracks = find_field(root, "tracks");
  if (tracks == nullptr || !tracks->is_array()) {
    return ErrorCode::invalid_argument;
  }

  ParseResult out;
  auto media = std::make_shared<DraftMediaSpec>();
  auto topology = std::make_shared<DraftTopology>();
  auto params = std::make_shared<DraftParams>();

  out.document.version = parse_version(root, out.warnings);
  media->canvas.width = canvas_w;
  media->canvas.height = canvas_h;

  parse_assets(root, *media, out.warnings);
  parse_tracks(root, *topology, out.warnings);

  if (const json* params_obj = find_field(root, "params"); params_obj != nullptr) {
    if (!params_obj->is_object()) {
      out.warnings.push_back("params: must be an object; ignored");
    } else {
      apply_params_object(*params_obj, *topology, *params, &out.warnings);
    }
  }

  out.document.media = std::move(media);
  out.document.topology = std::move(topology);
  out.document.params = std::move(params);
  return Expected<ParseResult>(std::move(out));
}

core::Status apply_params_patch(DraftParams& target, const DraftTopology& topology,
                                std::string_view params_json,
                                std::vector<std::string>* warnings) {
  const json patch = json::parse(params_json.begin(), params_json.end(), nullptr, false);
  if (patch.is_discarded() || !patch.is_object()) {
    return ErrorCode::invalid_argument;
  }
  apply_params_object(patch, topology, target, warnings);
  return {};
}

std::string serialize_draft(const DraftDocument& document, int indent) {
  const DraftMediaSpec empty_media{};
  const DraftTopology empty_topology{};
  const DraftParams empty_params{};
  const DraftMediaSpec& media = document.media ? *document.media : empty_media;
  const DraftTopology& topology = document.topology ? *document.topology : empty_topology;
  const DraftParams& params = document.params ? *document.params : empty_params;

  json root = json::object();
  root["version"] = document.version;
  root["canvas"] = json{{"width", media.canvas.width}, {"height", media.canvas.height}};

  json assets_obj = json::object();
  for (const auto& [asset_key, asset] : media.assets) {
    const std::string& id = asset.id.empty() ? asset_key : asset.id;
    auto serialize_idt_and_co = [&](json& entry) {
      if (asset.idt.has_value() && !asset.idt->lut_path.empty()) {
        json idt_obj = json{{"lut", asset.idt->lut_path}};
        if (const char* tf = idt_transfer_name(asset.idt->output_transfer); tf != nullptr) {
          idt_obj["output_transfer"] = tf;
        }
        if (const char* p = idt_primaries_name(asset.idt->output_primaries); p != nullptr) {
          idt_obj["output_primaries"] = p;
        }
        entry["idt"] = std::move(idt_obj);
      }
      if (asset.color_override.has_value() && !asset.color_override->empty()) {
        json co_obj = json::object();
        if (const char* p = idt_primaries_name(asset.color_override->primaries); p != nullptr) {
          co_obj["primaries"] = p;
        }
        if (const char* tf = idt_transfer_name(asset.color_override->transfer); tf != nullptr) {
          co_obj["transfer"] = tf;
        }
        if (const char* m = color_matrix_name(asset.color_override->matrix); m != nullptr) {
          co_obj["matrix"] = m;
        }
        if (const char* r = color_range_name(asset.color_override->range); r != nullptr) {
          co_obj["range"] = r;
        }
        if (!co_obj.empty()) {
          entry["color_override"] = std::move(co_obj);
        }
      }
    };

    json entry = json::object();
    if (asset.kind == AssetKind::inline_effect) {
      serialize_inline_effect_asset(asset.inline_effect.value_or(DraftInlineEffect{}), entry);
    } else if (asset.kind == AssetKind::vector) {
      entry["kind"] = "vector";
      if (!asset.path.empty()) {
        entry["path"] = asset.path;
      }
      if (!asset.inline_svg.empty()) {
        entry["svg"] = asset.inline_svg;
      }
      if (asset.view_box.has_value() && asset.view_box->valid()) {
        entry["view_box"] = json::array({asset.view_box->width, asset.view_box->height});
      }
      serialize_idt_and_co(entry);
    } else {
      entry["path"] = asset.path;
      serialize_idt_and_co(entry);
      detail::serialize_asset_text_fields(asset, entry);
    }
    assets_obj[id] = std::move(entry);
  }
  root["assets"] = std::move(assets_obj);

  // 统计全草稿 clip_id 出现次数：唯一时输出扁平 "clip_id"，跨轨重名时输出 "track_id/clip_id"。
  std::unordered_map<std::string, std::size_t> clip_id_counts;
  json tracks_arr = json::array();
  for (std::size_t track_idx = 0; track_idx < topology.tracks.size(); ++track_idx) {
    const DraftTrack& track = topology.tracks[track_idx];
    json track_obj = json::object();
    track_obj["id"] = track.id;
    track_obj["kind"] = track_kind_name(track.kind);
    detail::serialize_subtitle_track_fields(track, track_obj);
    if (track.kind == TrackKind::video) {
      if (track.is_guide) {
        track_obj["guide"] = true;
      }
      if (track.is_adjustment) {
        track_obj["adjustment"] = true;
      }
      if (track.matte.has_value() &&
          (!track.matte->track_id.empty() || !track.matte->from_effect_id.empty())) {
        json matte_obj = json::object();
        if (!track.matte->track_id.empty()) {
          matte_obj["track"] = track.matte->track_id;
        } else {
          matte_obj["from_effect"] = track.matte->from_effect_id;
        }
        if (track.matte->mode != core::MaskMode::alpha) {
          matte_obj["mode"] = core::mask_mode_name(track.matte->mode);
        }
        if (!track.matte->port_name.empty()) {
          matte_obj["port"] = track.matte->port_name;
        } else if (track.matte->port != 0U) {
          matte_obj["port"] = static_cast<unsigned>(track.matte->port);
        }
        track_obj["matte"] = std::move(matte_obj);
      }
      if (!track.effects.empty()) {
        json tfx_arr = json::array();
        for (const DraftClipEffect& fx : track.effects) {
          tfx_arr.push_back(json{{"id", fx.id}, {"asset", fx.asset_id}});
        }
        track_obj["effects"] = std::move(tfx_arr);
      }
    }

    const std::uint32_t default_layer =
        (track.kind == TrackKind::video) ? static_cast<std::uint32_t>(track_idx) : 0U;
    json clips_arr = json::array();
    for (const DraftClip& clip : track.clips) {
      ++clip_id_counts[clip.id];
      json clip_obj = json::object();
      clip_obj["id"] = clip.id;
      clip_obj["type"] = clip_kind_name(clip.kind);
      if ((clip.kind != ClipKind::text && clip.kind != ClipKind::adjustment) ||
          !clip.asset_id.empty()) {
        clip_obj["asset"] = clip.asset_id;
      }
      if (clip.layer != default_layer) {
        clip_obj["layer"] = clip.layer;
      }
      clip_obj["timeline"] = json{{"start", clip.timeline_start_ms}, {"end", clip.timeline_end_ms}};
      if (clip.kind == ClipKind::generator) {
        if (clip.source_in_ms != 0) {
          clip_obj["source"] = json{{"in", clip.source_in_ms}};
        }
        if (clip.speed != 1.0) {
          clip_obj["speed"] = clip.speed;
        }
        if (clip.reversed) {
          clip_obj["reversed"] = true;
        }
      } else if (clip.kind != ClipKind::image && clip.kind != ClipKind::text &&
                 clip.kind != ClipKind::adjustment) {
        clip_obj["source"] = json{{"in", clip.source_in_ms}};
        if (clip.speed != 1.0) {
          clip_obj["speed"] = clip.speed;
        }
        if (!clip.preserve_pitch) {
          clip_obj["preserve_pitch"] = false;
        }
        if (clip.reversed) {
          clip_obj["reversed"] = true;
        }
        if (clip.kind == ClipKind::video && !clip.has_audio) {
          clip_obj["has_audio"] = false;
        }
      }
      detail::serialize_text_clip_fields(clip, clip_obj);
      if (!clip.effects.empty()) {
        json fx_arr = json::array();
        for (const DraftClipEffect& fx : clip.effects) {
          json fx_obj = json{{"id", fx.id}, {"asset", fx.asset_id}};
          if (fx.start.has_value() && fx.end.has_value()) {
            fx_obj["start"] = *fx.start;
            fx_obj["end"] = *fx.end;
          }
          fx_arr.push_back(std::move(fx_obj));
        }
        clip_obj["effects"] = std::move(fx_arr);
      }
      clips_arr.push_back(std::move(clip_obj));
    }
    track_obj["clips"] = std::move(clips_arr);
    if (!track.transitions.empty()) {
      json trans_arr = json::array();
      for (const DraftTransition& tr : track.transitions) {
        json tr_obj = json::object();
        tr_obj["id"] = tr.id;
        tr_obj["from_clip"] = tr.from_clip;
        tr_obj["to_clip"] = tr.to_clip;
        if (!tr.asset_id.empty()) {
          tr_obj["asset"] = tr.asset_id;
        }
        tr_obj["duration"] = tr.duration_ms;
        if (tr.alignment != 0.5) {
          tr_obj["alignment"] = tr.alignment;
        }
        if (tr.layout != TransitionLayout::handle) {
          tr_obj["layout"] = transition_layout_name(tr.layout);
        }
        if (tr.overflow != core::EdgeOverflowPolicy::freeze_edge) {
          tr_obj["overflow"] = overflow_policy_name(tr.overflow);
        }
        trans_arr.push_back(std::move(tr_obj));
      }
      track_obj["transitions"] = std::move(trans_arr);
    }
    tracks_arr.push_back(std::move(track_obj));
  }
  root["tracks"] = std::move(tracks_arr);

  if (!params.tracks.empty() || !params.clips.empty() || !params.effects.empty()) {
    json params_obj = json::object();
    if (!params.tracks.empty()) {
      json tp_map = json::object();
      for (const auto& [track_id, tp] : params.tracks) {
        json entry = json::object();
        if (tp.volume != core::AnimTrack<double>(1.0)) {
          entry["volume"] = serialize_anim_double(tp.volume);
        }
        if (tp.mute) {
          entry["mute"] = true;
        }
        if (tp.text_style != TextStyleParams{}) {
          detail::serialize_text_style_params(tp.text_style, entry);
        }
        if (tp.subtitle_position != SubtitlePositionParams{}) {
          detail::serialize_subtitle_position(tp.subtitle_position, entry);
        }
        if (!entry.empty()) {
          tp_map[track_id] = std::move(entry);
        }
      }
      if (!tp_map.empty()) {
        params_obj["tracks"] = std::move(tp_map);
      }
    }
    if (!params.clips.empty()) {
      json cp_map = json::object();
      for (const auto& [key, cp] : params.clips) {
        const std::string& track_id = key.first;
        const std::string& clip_id = key.second;
        json entry = json::object();
        if (cp.transform.translate_x != core::AnimTrack<double>(0.0)) {
          entry["x"] = serialize_anim_double(cp.transform.translate_x);
        }
        if (cp.transform.translate_y != core::AnimTrack<double>(0.0)) {
          entry["y"] = serialize_anim_double(cp.transform.translate_y);
        }
        const core::AnimTrack<double> kUnitScale{1.0};
        if (cp.transform.scale_x != kUnitScale || cp.transform.scale_y != kUnitScale) {
          if (cp.transform.scale_x == cp.transform.scale_y) {
            entry["scale"] = serialize_anim_double(cp.transform.scale_x);
          } else {
            if (cp.transform.scale_x != kUnitScale) {
              entry["scale_x"] = serialize_anim_double(cp.transform.scale_x);
            }
            if (cp.transform.scale_y != kUnitScale) {
              entry["scale_y"] = serialize_anim_double(cp.transform.scale_y);
            }
          }
        }
        if (cp.transform.rotation_deg != core::AnimTrack<double>(0.0)) {
          entry["rotation"] = serialize_anim_double(cp.transform.rotation_deg);
        }
        if (cp.transform.anchor_x != core::AnimTrack<double>(0.5)) {
          entry["anchor_x"] = serialize_anim_double(cp.transform.anchor_x);
        }
        if (cp.transform.anchor_y != core::AnimTrack<double>(0.5)) {
          entry["anchor_y"] = serialize_anim_double(cp.transform.anchor_y);
        }
        if (cp.transform.flip_x) {
          entry["flip_x"] = true;
        }
        if (cp.transform.flip_y) {
          entry["flip_y"] = true;
        }
        if (cp.opacity != core::AnimTrack<double>(1.0)) {
          entry["opacity"] = serialize_anim_double(cp.opacity);
        }
        if (cp.crop_left != core::AnimTrack<double>(0.0)) {
          entry["crop_left"] = serialize_anim_double(cp.crop_left);
        }
        if (cp.crop_top != core::AnimTrack<double>(0.0)) {
          entry["crop_top"] = serialize_anim_double(cp.crop_top);
        }
        if (cp.crop_right != core::AnimTrack<double>(0.0)) {
          entry["crop_right"] = serialize_anim_double(cp.crop_right);
        }
        if (cp.crop_bottom != core::AnimTrack<double>(0.0)) {
          entry["crop_bottom"] = serialize_anim_double(cp.crop_bottom);
        }
        if (cp.blend_mode != core::BlendMode::source_over) {
          entry["blend_mode"] = blend_mode_name(cp.blend_mode);
        }
        if (cp.sizing_mode.has_value()) {
          entry["sizing_mode"] = sizing_mode_name(*cp.sizing_mode);
        }
        if (cp.volume != core::AnimTrack<double>(1.0)) {
          entry["volume"] = serialize_anim_double(cp.volume);
        }
        if (cp.mute) {
          entry["mute"] = true;
        }
        if (cp.fade_in_ms != 0) {
          entry["fade_in"] = cp.fade_in_ms;
        }
        if (cp.fade_out_ms != 0) {
          entry["fade_out"] = cp.fade_out_ms;
        }
        if (!cp.text_style.empty()) {
          detail::serialize_text_style_override(cp.text_style, entry);
        }
        if (!cp.vector_style.empty()) {
          serialize_vector_style(cp.vector_style, entry);
        }
        if (!cp.args.empty()) {
          entry["args"] = detail::serialize_args_with_json_support(cp.args, cp.json_arg_keys);
        }
        if (!entry.empty()) {
          const bool unique_id = clip_id_counts[clip_id] <= 1U;
          std::string out_key;
          if (unique_id) {
            out_key = clip_id;
          } else {
            out_key.reserve(track_id.size() + 1U + clip_id.size());
            out_key += track_id;
            out_key += '/';
            out_key += clip_id;
          }
          cp_map[out_key] = std::move(entry);
        }
      }
      if (!cp_map.empty()) {
        params_obj["clips"] = std::move(cp_map);
      }
    }
    if (!params.effects.empty()) {
      json ep_map = json::object();
      for (const auto& [effect_id, ep] : params.effects) {
        json entry = json::object();
        if (ep.bypass) {
          entry["bypass"] = true;
        }
        if (!ep.args.empty()) {
          entry["args"] = detail::serialize_args_with_json_support(ep.args, ep.json_arg_keys);
        }
        if (!entry.empty()) {
          ep_map[effect_id] = std::move(entry);
        }
      }
      if (!ep_map.empty()) {
        params_obj["effects"] = std::move(ep_map);
      }
    }
    if (!params_obj.empty()) {
      root["params"] = std::move(params_obj);
    }
  }

  return indent < 0 ? root.dump() : root.dump(indent);
}

}  // namespace yacut::draft
