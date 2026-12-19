// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/core/numeric_cast.hpp"
#include "yacut/draft/draft_loader.hpp"

// 异常可能被关闭（Android -fno-exceptions）：解析一律走非抛出重载，字段访问
// 全部经过本文件的类型检查助手。
#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace yacut::draft {
namespace {

using core::Clip;
using core::ClipId;
using core::ErrorCode;
using core::LayerTransform;
using core::Timestamp;
using nlohmann::json;

// ---------- 字段助手：先检查类型再取值，禁止未检查的 get/at ----------

const json* find_field(const json& object, const char* key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto it = object.find(key);
  return it == object.end() ? nullptr : &*it;
}

std::optional<std::int64_t> read_int(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (value->is_number_unsigned()) {
    const auto raw = value->get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
  }
  if (!value->is_number_integer()) {
    return std::nullopt;
  }
  return value->get<std::int64_t>();
}

std::optional<double> read_number(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr || !value->is_number()) {
    return std::nullopt;
  }
  return value->get<double>();
}

std::optional<std::string> read_string(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr || !value->is_string()) {
    return std::nullopt;
  }
  return value->get<std::string>();
}

std::optional<bool> read_bool(const json& object, const char* key) {
  const json* value = find_field(object, key);
  if (value == nullptr || !value->is_boolean()) {
    return std::nullopt;
  }
  return value->get<bool>();
}

std::int64_t saturating_add_i64(std::int64_t a, std::int64_t b) noexcept {
  if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) {
    return std::numeric_limits<std::int64_t>::max();
  }
  if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) {
    return std::numeric_limits<std::int64_t>::min();
  }
  return a + b;
}

std::int64_t saturating_sub_i64(std::int64_t a, std::int64_t b) noexcept {
  if (b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) {
    return std::numeric_limits<std::int64_t>::max();
  }
  if (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b) {
    return std::numeric_limits<std::int64_t>::min();
  }
  return a - b;
}

std::int64_t safe_round_to_i64(double v) noexcept {
  constexpr double kTwoPow63 = 9223372036854775808.0;
  if (!std::isfinite(v)) {
    return 0;
  }
  if (v >= kTwoPow63) {
    return std::numeric_limits<std::int64_t>::max();
  }
  if (v <= -kTwoPow63) {
    return std::numeric_limits<std::int64_t>::min();
  }
  return static_cast<std::int64_t>(std::llround(v));
}

Timestamp ms_to_ns(std::int64_t ms) noexcept {
  constexpr std::int64_t kNsPerMs = 1'000'000;
  constexpr std::int64_t kMaxSafeMs = std::numeric_limits<std::int64_t>::max() / kNsPerMs;
  constexpr std::int64_t kMinSafeMs = std::numeric_limits<std::int64_t>::min() / kNsPerMs;
  const std::int64_t clamped = std::clamp(ms, kMinSafeMs, kMaxSafeMs);
  return Timestamp{clamped * kNsPerMs};
}

void push_warning(std::vector<std::string>* warnings, std::string msg) {
  if (warnings != nullptr) {
    warnings->push_back(std::move(msg));
  }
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

// L3：assets 对象 Map（支持 "a1": "media/a.mp4" 简写与 "a1": {"path": "media/a.mp4", "idt": {...}} 对象写法）。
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
      const auto path = read_string(val, "path");
      if (!path) {
        warnings.push_back("asset '" + id + "': missing or invalid path; skipped");
        continue;
      }
      DraftAsset asset;
      asset.id = id;
      asset.path = *path;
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
      if (const json* idt_obj = find_field(val, "idt"); idt_obj != nullptr && !idt_obj->is_null()) {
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
            read_enum_field(*idt_obj, "output_primaries", parse_idt_primaries, idt.output_primaries,
                            "asset '" + id + "'.idt.output_primaries");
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
      media.assets.emplace(id, std::move(asset));
      continue;
    }
    warnings.push_back("asset '" + id + "': must be a string path or object; skipped");
  }
}

// L2：纯拓扑片段解析（不含参数）。
void parse_clip(const json& clip_object, std::size_t index, const std::string& track_id,
                TrackKind track_kind, std::uint32_t default_layer,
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
    if (track_kind == TrackKind::video && *type == "video") {
      clip_kind = ClipKind::video;
      valid_type = true;
    } else if (track_kind == TrackKind::video && *type == "image") {
      clip_kind = ClipKind::image;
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
  const bool is_image = (clip_kind == ClipKind::image);

  const auto asset_id = read_string(clip_object, "asset");
  if (!asset_id) {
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
  if (!is_image) {
    const json* source_object = find_field(clip_object, "source");
    if (source_object == nullptr || !source_object->is_object()) {
      warnings.push_back(label + ": source must be an object; skipped");
      return;
    }
    const auto in = read_int(*source_object, "in");
    if (!in || *in < 0) {
      warnings.push_back(label + ": source.in must be a non-negative integer; skipped");
      return;
    }
    source_begin = *in;
  }

  bool reversed = false;
  if (!is_image && find_field(clip_object, "reversed") != nullptr) {
    const auto value = read_bool(clip_object, "reversed");
    if (value) {
      reversed = *value;
    } else {
      warnings.push_back(label + ": reversed must be boolean; using false");
    }
  }

  double speed = 1.0;
  if (!is_image && find_field(clip_object, "speed") != nullptr) {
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
  if (!is_image && find_field(clip_object, "preserve_pitch") != nullptr) {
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
  clip.asset_id = *asset_id;
  clip.layer = layer;
  clip.timeline_start_ms = *start;
  clip.timeline_end_ms = *end;
  clip.source_in_ms = source_begin;
  clip.speed = speed;
  clip.preserve_pitch = preserve_pitch;
  clip.reversed = reversed;
  clip.has_audio = has_audio;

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
        clip.effects.push_back(DraftClipEffect{*fx_id, *fx_asset});
      }
    }
  }

  out_track.clips.push_back(std::move(clip));
}

void parse_transitions(const json& track_obj, const std::string& track_id, TrackKind track_kind,
                       std::unordered_set<std::string>& seen_transition_ids, DraftTrack& out_track,
                       std::vector<std::string>& warnings);

void apply_effect_params_obj(const std::string& effect_id, const json& obj, DraftParams& target,
                             std::vector<std::string>* warnings);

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
    } else {
      warnings.push_back("track '" + *id + "': unknown kind; skipped");
      continue;
    }

    const json* clips = find_field(track_obj, "clips");
    if (clips != nullptr) {
      if (!clips->is_array()) {
        warnings.push_back("track '" + *id + "': clips must be an array; ignored");
      } else {
        std::unordered_set<std::string> seen_clip_ids;
        track.clips.reserve(clips->size());
        const std::uint32_t default_layer =
            (track.kind == TrackKind::video) ? static_cast<std::uint32_t>(index) : 0U;
        for (std::size_t c_idx = 0; c_idx < clips->size(); ++c_idx) {
          parse_clip((*clips)[c_idx], c_idx, *id, track.kind, default_layer, seen_clip_ids, track,
                     warnings);
        }
        track.normalize_clips();
      }
    }
    parse_transitions(track_obj, *id, track.kind, seen_transition_ids, track, warnings);
    topology.tracks.push_back(std::move(track));
  }
}

// ---------- L1：顶层 params 对象解析与 RFC 7396 Merge Patch ----------

template <typename T>
void parse_keyframe_timing_fields(const json& item, core::AnimKeyframe<T>& kf,
                                  const std::string& kf_label,
                                  std::vector<std::string>* warnings) {
  const json* easing_field = find_field(item, "easing");
  if (easing_field == nullptr) {
    easing_field = find_field(item, "interp");
  }
  if (easing_field != nullptr) {
    if (easing_field->is_string()) {
      if (const auto parsed = core::parse_easing_kind(easing_field->get<std::string>());
          parsed.has_value()) {
        kf.easing = *parsed;
      } else {
        push_warning(warnings, kf_label + ": unknown easing; using linear");
      }
    } else {
      push_warning(warnings, kf_label + ": easing must be a string; ignored");
    }
  }
  if (const json* ease_field = find_field(item, "ease"); ease_field != nullptr) {
    if (ease_field->is_array() && ease_field->size() == 4U &&
        (*ease_field)[0].is_number() && (*ease_field)[1].is_number() &&
        (*ease_field)[2].is_number() && (*ease_field)[3].is_number()) {
      const auto x1 = core::try_double_to_float((*ease_field)[0].get<double>());
      const auto y1 = core::try_double_to_float((*ease_field)[1].get<double>());
      const auto x2 = core::try_double_to_float((*ease_field)[2].get<double>());
      const auto y2 = core::try_double_to_float((*ease_field)[3].get<double>());
      if (x1 && y1 && x2 && y2) {
        kf.ease = {*x1, *y1, *x2, *y2};
      } else {
        push_warning(warnings, kf_label + ": ease values out of float range; ignored");
      }
    } else {
      push_warning(warnings, kf_label + ": ease must be [x1,y1,x2,y2]; ignored");
    }
  }
  const auto read_handle = [&](const char* key, double& dt, double& dv) {
    const json* h = find_field(item, key);
    if (h == nullptr) {
      return;
    }
    if (h->is_array() && h->size() == 2U && (*h)[0].is_number() && (*h)[1].is_number()) {
      const double hdt = (*h)[0].get<double>();
      const double hdv = (*h)[1].get<double>();
      if (std::isfinite(hdt) && std::isfinite(hdv)) {
        dt = hdt;
        dv = hdv;
      }
    } else {
      push_warning(warnings, kf_label + "." + key + ": must be [dt, dv]; ignored");
    }
  };
  read_handle("in_handle", kf.in_dt, kf.in_dv);
  read_handle("out_handle", kf.out_dt, kf.out_dv);
}

template <typename T>
void serialize_keyframe_timing_fields(const core::AnimKeyframe<T>& kf, json& item) {
  if (kf.easing != core::EasingKind::linear) {
    item["easing"] = std::string(core::easing_kind_name(kf.easing));
  }
  if (kf.easing == core::EasingKind::bezier) {
    item["ease"] = json::array({kf.ease[0], kf.ease[1], kf.ease[2], kf.ease[3]});
  }
  if (kf.in_dt != 0.0 || kf.in_dv != 0.0) {
    item["in_handle"] = json::array({kf.in_dt, kf.in_dv});
  }
  if (kf.out_dt != 0.0 || kf.out_dv != 0.0) {
    item["out_handle"] = json::array({kf.out_dt, kf.out_dv});
  }
}

// ---------- 泛型 AnimValue JSON 解析与序列化（覆盖全部 9 种 AnimValueType） ----------

template <typename T>
std::optional<T> parse_scalar_json(const json& val);

template <>
std::optional<double> parse_scalar_json<double>(const json& val) {
  if (!val.is_number()) {
    return std::nullopt;
  }
  const double d = val.get<double>();
  return std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
}

template <std::size_t N>
std::optional<std::array<double, N>> parse_double_array(const json& val) {
  if (!val.is_array() || val.size() != N) {
    return std::nullopt;
  }
  std::array<double, N> out{};
  for (std::size_t i = 0; i < N; ++i) {
    const auto elem = parse_scalar_json<double>(val[i]);
    if (!elem.has_value()) {
      return std::nullopt;
    }
    out[i] = *elem;
  }
  return out;
}

template <>
std::optional<std::int64_t> parse_scalar_json<std::int64_t>(const json& val) {
  if (val.is_number_unsigned()) {
    const auto raw = val.get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
  }
  if (!val.is_number_integer()) {
    return std::nullopt;
  }
  return val.get<std::int64_t>();
}

template <>
std::optional<core::BigNumber> parse_scalar_json<core::BigNumber>(const json& val) {
  if (val.is_string()) {
    return core::BigNumber::from_string(val.get<std::string>());
  }
  // 优先检查无符号整型，避免 (INT64_MAX, UINT64_MAX] 转 int64_t 发生负回绕。
  if (val.is_number_unsigned()) {
    return core::BigNumber::from_string(std::to_string(val.get<std::uint64_t>()));
  }
  if (val.is_number_integer()) {
    return core::BigNumber::from_int64(val.get<std::int64_t>());
  }
  if (val.is_number()) {
    return core::BigNumber::from_string(val.dump());
  }
  return std::nullopt;
}

template <>
std::optional<bool> parse_scalar_json<bool>(const json& val) {
  if (!val.is_boolean()) {
    return std::nullopt;
  }
  return val.get<bool>();
}

template <>
std::optional<core::Vec2> parse_scalar_json<core::Vec2>(const json& val) {
  const auto arr = parse_double_array<2U>(val);
  return arr ? std::optional<core::Vec2>(core::Vec2{(*arr)[0], (*arr)[1]}) : std::nullopt;
}

template <>
std::optional<core::Vec3> parse_scalar_json<core::Vec3>(const json& val) {
  const auto arr = parse_double_array<3U>(val);
  return arr ? std::optional<core::Vec3>(core::Vec3{(*arr)[0], (*arr)[1], (*arr)[2]})
             : std::nullopt;
}

template <>
std::optional<core::Vec4> parse_scalar_json<core::Vec4>(const json& val) {
  const auto arr = parse_double_array<4U>(val);
  return arr ? std::optional<core::Vec4>(core::Vec4{(*arr)[0], (*arr)[1], (*arr)[2], (*arr)[3]})
             : std::nullopt;
}

template <>
std::optional<core::ColorRGBA> parse_scalar_json<core::ColorRGBA>(const json& val) {
  const auto arr = parse_double_array<4U>(val);
  if (!arr) {
    return std::nullopt;
  }
  const auto r = core::try_double_to_float((*arr)[0]);
  const auto g = core::try_double_to_float((*arr)[1]);
  const auto b = core::try_double_to_float((*arr)[2]);
  const auto a = core::try_double_to_float((*arr)[3]);
  if (!r || !g || !b || !a) {
    return std::nullopt;
  }
  return core::ColorRGBA{*r, *g, *b, *a};
}

template <>
std::optional<std::string> parse_scalar_json<std::string>(const json& val) {
  if (!val.is_string()) {
    return std::nullopt;
  }
  return val.get<std::string>();
}

json serialize_scalar_json(double v) { return json(v); }
json serialize_scalar_json(std::int64_t v) { return json(v); }
json serialize_scalar_json(const core::BigNumber& v) { return json(v.to_string()); }
json serialize_scalar_json(bool v) { return json(v); }
json serialize_scalar_json(const core::Vec2& v) { return json::array({v.x, v.y}); }
json serialize_scalar_json(const core::Vec3& v) { return json::array({v.x, v.y, v.z}); }
json serialize_scalar_json(const core::Vec4& v) { return json::array({v.x, v.y, v.z, v.w}); }
json serialize_scalar_json(const core::ColorRGBA& v) {
  return json::array({v.r, v.g, v.b, v.a});
}
json serialize_scalar_json(const std::string& v) { return json(v); }

template <typename T>
std::optional<std::uint8_t> parse_interp_mode(const json& mode_field) {
  if (mode_field.is_number_unsigned() || mode_field.is_number_integer()) {
    const auto raw = mode_field.get<std::int64_t>();
    if (raw >= 0 && raw <= 255) {
      return static_cast<std::uint8_t>(raw);
    }
    return std::nullopt;
  }
  if (mode_field.is_string()) {
    const std::string s = mode_field.get<std::string>();
    if constexpr (std::is_same_v<T, core::ColorRGBA>) {
      if (s == "linear_rgba") return static_cast<std::uint8_t>(core::ColorInterpMode::linear_rgba);
      if (s == "oklab") return static_cast<std::uint8_t>(core::ColorInterpMode::oklab);
      if (s == "hsv") return static_cast<std::uint8_t>(core::ColorInterpMode::hsv);
      if (s == "srgb") return static_cast<std::uint8_t>(core::ColorInterpMode::srgb);
    } else if constexpr (std::is_same_v<T, std::string>) {
      if (s == "hold") return static_cast<std::uint8_t>(core::StringInterpMode::hold);
      if (s == "prefix") return static_cast<std::uint8_t>(core::StringInterpMode::prefix);
      if (s == "edit") return static_cast<std::uint8_t>(core::StringInterpMode::edit);
      if (s == "lex") return static_cast<std::uint8_t>(core::StringInterpMode::lex);
    } else if constexpr (std::is_same_v<T, std::int64_t>) {
      if (s == "linear") return std::uint8_t{0};
      if (s == "hold") return std::uint8_t{1};
    }
  }
  return std::nullopt;
}

template <typename T>
std::vector<core::AnimKeyframe<T>> parse_anim_keyframes_array(const json& kfs_arr,
                                                              const std::string& label,
                                                              std::vector<std::string>* warnings,
                                                              bool clamp_non_negative = false) {
  std::vector<core::AnimKeyframe<T>> frames;
  frames.reserve(kfs_arr.size());
  for (std::size_t i = 0; i < kfs_arr.size(); ++i) {
    const json& item = kfs_arr[i];
    const std::string kf_label = label + ".keyframes[" + std::to_string(i) + "]";
    if (!item.is_object()) {
      push_warning(warnings, kf_label + ": must be an object; skipped");
      continue;
    }
    const json* t_field = find_field(item, "t");
    const json* v_field = find_field(item, "v");
    if (t_field == nullptr || !t_field->is_number() || v_field == nullptr) {
      push_warning(warnings, kf_label + ": missing t or v; skipped");
      continue;
    }
    const double t_val = t_field->get<double>();
    if (!std::isfinite(t_val)) {
      push_warning(warnings, kf_label + ": non-finite t; skipped");
      continue;
    }
    auto parsed_v = parse_scalar_json<T>(*v_field);
    if (!parsed_v.has_value()) {
      push_warning(warnings, kf_label + ": invalid v for declared type; skipped");
      continue;
    }
    core::AnimKeyframe<T> kf;
    kf.t = t_val;
    if constexpr (std::is_same_v<T, double>) {
      kf.value = (clamp_non_negative && *parsed_v < 0.0) ? 0.0 : *parsed_v;
    } else {
      (void)clamp_non_negative;
      kf.value = std::move(*parsed_v);
    }
    parse_keyframe_timing_fields(item, kf, kf_label, warnings);

    if (const json* mode_field = find_field(item, "mode"); mode_field != nullptr) {
      if (const auto parsed_mode = parse_interp_mode<T>(*mode_field); parsed_mode.has_value()) {
        kf.mode = *parsed_mode;
      } else {
        push_warning(warnings, kf_label + ": invalid mode; ignored");
      }
    }

    if constexpr (std::is_same_v<T, core::Vec2> || std::is_same_v<T, core::Vec3>) {
      if (const json* in_sp = find_field(item, "in_spatial"); in_sp != nullptr) {
        if (auto parsed_sp = parse_scalar_json<T>(*in_sp); parsed_sp.has_value()) {
          kf.in_spatial = *parsed_sp;
          kf.has_spatial = true;
        } else {
          push_warning(warnings, kf_label + ".in_spatial: invalid vector; ignored");
        }
      }
      if (const json* out_sp = find_field(item, "out_spatial"); out_sp != nullptr) {
        if (auto parsed_sp = parse_scalar_json<T>(*out_sp); parsed_sp.has_value()) {
          kf.out_spatial = *parsed_sp;
          kf.has_spatial = true;
        } else {
          push_warning(warnings, kf_label + ".out_spatial: invalid vector; ignored");
        }
      }
    }

    frames.push_back(std::move(kf));
  }
  return frames;
}

template <typename T>
json serialize_anim_keyframes_json(const std::vector<core::AnimKeyframe<T>>& keyframes) {
  json arr = json::array();
  for (const auto& kf : keyframes) {
    json item = json{{"t", kf.t}, {"v", serialize_scalar_json(kf.value)}};
    serialize_keyframe_timing_fields(kf, item);
    if (kf.mode != 0U) {
      item["mode"] = static_cast<std::uint32_t>(kf.mode);
    }
    if constexpr (std::is_same_v<T, core::Vec2> || std::is_same_v<T, core::Vec3>) {
      if (kf.has_spatial) {
        item["in_spatial"] = serialize_scalar_json(kf.in_spatial);
        item["out_spatial"] = serialize_scalar_json(kf.out_spatial);
      }
    }
    arr.push_back(std::move(item));
  }
  return arr;
}

std::optional<core::AnimTrack<double>> parse_anim_double(const json& field, double default_val,
                                                         bool clamp_non_negative,
                                                         const std::string& label,
                                                         std::vector<std::string>* warnings) {
  if (field.is_null()) {
    return core::AnimTrack<double>(default_val);
  }
  if (field.is_number()) {
    const auto parsed = parse_scalar_json<double>(field);
    if (!parsed.has_value()) {
      push_warning(warnings, label + ": non-finite number ignored");
      return std::nullopt;
    }
    const double v = (clamp_non_negative && *parsed < 0.0) ? 0.0 : *parsed;
    return core::AnimTrack<double>(v);
  }
  if (field.is_object()) {
    const json* kfs = find_field(field, "keyframes");
    if (kfs == nullptr || !kfs->is_array()) {
      push_warning(warnings, label + ": keyframe object must contain a keyframes array; ignored");
      return std::nullopt;
    }
    auto frames = parse_anim_keyframes_array<double>(*kfs, label, warnings, clamp_non_negative);
    if (frames.empty()) {
      return core::AnimTrack<double>(default_val);
    }
    return core::AnimTrack<double>::from_keyframes(std::move(frames));
  }
  push_warning(warnings, label + ": must be a number or keyframe object; ignored");
  return std::nullopt;
}

json serialize_anim_double(const core::AnimTrack<double>& track) {
  if (track.is_constant()) {
    return json(track.constant);
  }
  return json{{"keyframes", serialize_anim_keyframes_json(track.keyframes)}};
}

core::AnimTrack<double> scale_anim_track(const core::AnimTrack<double>& track, double factor) {
  core::AnimTrack<double> out = track;
  out.constant *= factor;
  for (core::AnimKeyframe<double>& kf : out.keyframes) {
    kf.value *= factor;
    kf.in_dv *= factor;
    kf.out_dv *= factor;
  }
  return out;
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

core::AnimatedLayerTransform compile_animated_layer_params(const DraftClipParams& cp,
                                                           const DraftCanvas& canvas) {
  core::AnimatedLayerTransform out;
  out.scale_x = cp.transform.scale_x;
  out.scale_y = cp.transform.scale_y;
  out.translate_x = scale_anim_track(cp.transform.translate_x, static_cast<double>(canvas.width));
  out.translate_y = scale_anim_track(cp.transform.translate_y, static_cast<double>(canvas.height));
  out.rotation_deg = cp.transform.rotation_deg;
  out.anchor_x = cp.transform.anchor_x;
  out.anchor_y = cp.transform.anchor_y;
  out.flip_x = cp.transform.flip_x;
  out.flip_y = cp.transform.flip_y;
  out.opacity = cp.opacity;
  out.crop_left = cp.crop_left;
  out.crop_top = cp.crop_top;
  out.crop_right = cp.crop_right;
  out.crop_bottom = cp.crop_bottom;
  out.blend_mode = cp.blend_mode;
  return out;
}

bool clip_has_visual_override(const DraftClipParams& cp) noexcept {
  const DraftClipParams def{};
  return cp.transform != def.transform || cp.opacity != def.opacity ||
         cp.crop_left != def.crop_left || cp.crop_top != def.crop_top ||
         cp.crop_right != def.crop_right || cp.crop_bottom != def.crop_bottom ||
         cp.blend_mode != def.blend_mode;
}

bool clip_has_audio_override(const DraftClipParams& cp) noexcept {
  const DraftClipParams def{};
  return cp.volume != def.volume || cp.mute != def.mute || cp.fade_in_ms != def.fade_in_ms ||
         cp.fade_out_ms != def.fade_out_ms;
}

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
  target.set_track_params(track_id, tp);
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
  const bool is_video_track = (track_kind == TrackKind::video);
  const bool is_image = (clip_kind == ClipKind::image);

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

  target.set_clip_params(track_id, clip_id, cp);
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

const char* track_kind_name(TrackKind kind) noexcept {
  return kind == TrackKind::audio ? "audio" : "video";
}

const char* clip_kind_name(ClipKind kind) noexcept {
  switch (kind) {
    case ClipKind::video:
      return "video";
    case ClipKind::image:
      return "image";
    case ClipKind::audio:
      return "audio";
  }
  return "video";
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
        warnings.push_back(label + ": asset must be a string; using built-in cross_dissolve");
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

std::optional<core::AnimValueType> infer_anim_value_type(const json& val) noexcept {
  if (val.is_boolean()) {
    return core::AnimValueType::boolean;
  }
  if (val.is_number()) {
    return core::AnimValueType::f64;
  }
  if (val.is_string()) {
    return core::AnimValueType::string;
  }
  if (val.is_array()) {
    const auto all_numbers = [&val]() {
      for (const json& e : val) {
        if (!e.is_number()) {
          return false;
        }
      }
      return true;
    };
    if (all_numbers()) {
      if (val.size() == 2U) return core::AnimValueType::vec2;
      if (val.size() == 3U) return core::AnimValueType::vec3;
      if (val.size() == 4U) return core::AnimValueType::vec4;
    }
  }
  return std::nullopt;
}

template <typename T>
std::optional<core::AnimTrack<T>> parse_typed_anim_track(const json& field, bool is_wrapped_obj,
                                                         const std::string& label,
                                                         std::vector<std::string>* warnings) {
  if (!is_wrapped_obj) {
    auto scalar = parse_scalar_json<T>(field);
    if (!scalar.has_value()) {
      push_warning(warnings, label + ": invalid scalar value; ignored");
      return std::nullopt;
    }
    return core::AnimTrack<T>(std::move(*scalar));
  }

  if (const json* kfs = find_field(field, "keyframes"); kfs != nullptr) {
    if (!kfs->is_array()) {
      push_warning(warnings, label + ": keyframes must be an array; ignored");
      return std::nullopt;
    }
    auto frames = parse_anim_keyframes_array<T>(*kfs, label, warnings);
    if (frames.empty()) {
      push_warning(warnings, label + ": keyframes array has no valid entries; ignored");
      return std::nullopt;
    }
    return core::AnimTrack<T>::from_keyframes(std::move(frames));
  }

  const json* value_field = find_field(field, "value");
  if (value_field == nullptr) {
    push_warning(warnings, label + ": object must contain 'value' or 'keyframes'; ignored");
    return std::nullopt;
  }
  auto scalar = parse_scalar_json<T>(*value_field);
  if (!scalar.has_value()) {
    push_warning(warnings, label + ": invalid value for declared type; ignored");
    return std::nullopt;
  }
  return core::AnimTrack<T>(std::move(*scalar));
}

std::optional<core::AnimValue> parse_anim_value_json(const json& field, const std::string& label,
                                                     std::vector<std::string>* warnings) {
  std::optional<core::AnimValueType> type;
  bool is_wrapped_obj = false;

  if (field.is_object()) {
    is_wrapped_obj = true;
    if (const json* type_field = find_field(field, "type"); type_field != nullptr) {
      if (!type_field->is_string()) {
        push_warning(warnings, label + ": type must be a string; ignored");
        return std::nullopt;
      }
      type = core::parse_anim_value_type(type_field->get<std::string>());
      if (!type.has_value()) {
        push_warning(warnings, label + ": unknown type '" + type_field->get<std::string>() +
                                   "'; ignored");
        return std::nullopt;
      }
    } else if (const json* kfs = find_field(field, "keyframes");
               kfs != nullptr && kfs->is_array()) {
      for (const json& item : *kfs) {
        if (const json* v = find_field(item, "v"); v != nullptr) {
          type = infer_anim_value_type(*v);
          if (type.has_value()) {
            break;
          }
        }
      }
      if (!type.has_value()) {
        push_warning(warnings, label + ": cannot infer type from keyframes; ignored");
        return std::nullopt;
      }
    } else if (const json* val = find_field(field, "value"); val != nullptr) {
      type = infer_anim_value_type(*val);
      if (!type.has_value()) {
        push_warning(warnings, label + ": cannot infer type from value; ignored");
        return std::nullopt;
      }
    } else {
      push_warning(warnings, label + ": object must contain 'value' or 'keyframes'; ignored");
      return std::nullopt;
    }
  } else {
    type = infer_anim_value_type(field);
    if (!type.has_value()) {
      push_warning(warnings, label + ": unsupported literal type; ignored");
      return std::nullopt;
    }
  }

  auto dispatch = [&](auto tag) -> std::optional<core::AnimValue> {
    using T = decltype(tag);
    auto track = parse_typed_anim_track<T>(field, is_wrapped_obj, label, warnings);
    if (!track.has_value()) {
      return std::nullopt;
    }
    return core::AnimValue{std::move(*track)};
  };

  switch (*type) {
    case core::AnimValueType::f64:
      return dispatch(double{});
    case core::AnimValueType::i64:
      return dispatch(std::int64_t{});
    case core::AnimValueType::big_number:
      return dispatch(core::BigNumber{});
    case core::AnimValueType::boolean:
      return dispatch(bool{});
    case core::AnimValueType::vec2:
      return dispatch(core::Vec2{});
    case core::AnimValueType::vec3:
      return dispatch(core::Vec3{});
    case core::AnimValueType::vec4:
      return dispatch(core::Vec4{});
    case core::AnimValueType::color_rgba:
      return dispatch(core::ColorRGBA{});
    case core::AnimValueType::string:
      return dispatch(std::string{});
  }
  return std::nullopt;
}

json serialize_anim_value_json(const core::AnimValue& value) {
  const std::string type_name(core::anim_value_type_name(core::anim_value_type(value)));
  return std::visit(
      [&](const auto& track) -> json {
        json out = json::object();
        out["type"] = type_name;
        if (track.is_constant()) {
          out["value"] = serialize_scalar_json(track.constant);
          return out;
        }
        out["keyframes"] = serialize_anim_keyframes_json(track.keyframes);
        return out;
      },
      value);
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
    } else if (!args->is_object()) {
      push_warning(warnings, label + ".args: must be an object; ignored");
    } else {
      for (auto it = args->begin(); it != args->end(); ++it) {
        const std::string& arg_name = it.key();
        const json& arg_val = it.value();
        if (arg_name.empty()) {
          push_warning(warnings, label + ".args: empty key; skipped");
          continue;
        }
        if (arg_val.is_null()) {
          ep.args.erase(arg_name);
          continue;
        }
        if (auto parsed = parse_anim_value_json(arg_val, label + ".args['" + arg_name + "']",
                                                warnings);
            parsed.has_value()) {
          ep.args.insert_or_assign(arg_name, std::move(*parsed));
        }
      }
    }
  }
  target.set_effect_params(effect_id, ep);
}

// ---------- 轨道转场纯函数展开（compile_draft 与 build_effect_params 共用） ----------

struct ExpandedTrackClip {
  const DraftClip* spec = nullptr;
  std::size_t spec_index = 0;
  std::int64_t orig_start_ms = 0;
  std::int64_t orig_end_ms = 0;
  std::int64_t orig_dur_ms = 0;
  double speed = 1.0;
  bool reversed = false;
  bool is_image = false;

  std::int64_t timeline_start_ms = 0;
  std::int64_t timeline_end_ms = 0;
  Timestamp source_in{0};
  Timestamp source_out{0};
  core::EdgeOverflowPolicy overflow_policy = core::EdgeOverflowPolicy::transparent;
  std::int64_t transition_fade_in_ms = 0;
  std::int64_t transition_fade_out_ms = 0;
};

struct ExpandedTransition {
  const DraftTransition* spec = nullptr;
  std::size_t from_idx = 0;
  std::size_t to_idx = 0;
  double alignment = 0.5;
  std::int64_t pre_ms = 0;
  std::int64_t post_ms = 0;
  std::int64_t effective_dur_ms = 0;
};

struct TrackExpansionResult {
  std::vector<ExpandedTrackClip> clips;
  std::vector<ExpandedTransition> transitions;
};

TrackExpansionResult expand_track_clips_and_transitions(
    const DraftTrack& track_spec, std::unordered_set<std::string>& seen_global_transition_ids,
    std::vector<std::string>* warnings) {
  TrackExpansionResult out;
  out.clips.reserve(track_spec.clips.size());

  std::unordered_set<std::string> seen_clip_ids;
  std::unordered_map<std::string, std::size_t> clip_id_to_idx;
  for (std::size_t index = 0; index < track_spec.clips.size(); ++index) {
    const DraftClip& clip_spec = track_spec.clips[index];
    const std::string label = "track '" + track_spec.id + "' clip #" + std::to_string(index);

    if (clip_spec.id.empty()) {
      push_warning(warnings, label + ": missing or empty id; skipped");
      continue;
    }
    if (!seen_clip_ids.insert(clip_spec.id).second) {
      push_warning(warnings, label + ": duplicate id '" + clip_spec.id + "'; skipped");
      continue;
    }

    const bool is_image = (clip_spec.kind == ClipKind::image);
    const bool valid_kind =
        (track_spec.kind == TrackKind::video &&
         (clip_spec.kind == ClipKind::video || clip_spec.kind == ClipKind::image)) ||
        (track_spec.kind == TrackKind::audio && clip_spec.kind == ClipKind::audio);
    if (!valid_kind) {
      push_warning(warnings, label + ": mismatched clip kind; skipped");
      continue;
    }
    if (clip_spec.timeline_start_ms < 0 ||
        clip_spec.timeline_end_ms <= clip_spec.timeline_start_ms) {
      push_warning(warnings, label + ": invalid timeline window; skipped");
      continue;
    }

    const double speed = is_image ? 1.0 : (clip_spec.speed > 0.0 ? clip_spec.speed : 1.0);
    const bool reversed = is_image ? false : clip_spec.reversed;
    const std::int64_t source_begin = is_image ? 0 : clip_spec.source_in_ms;
    if (!is_image && source_begin < 0) {
      push_warning(warnings, label + ": source.in < 0; skipped");
      continue;
    }

    const std::int64_t dur_ms =
        saturating_sub_i64(clip_spec.timeline_end_ms, clip_spec.timeline_start_ms);
    const Timestamp window_ns = ms_to_ns(dur_ms);
    const double span_value = static_cast<double>(window_ns.count()) * speed;
    constexpr double kTwoPow63 = 9223372036854775808.0;
    if (!(span_value >= 1.0) || !std::isfinite(span_value) || span_value >= kTwoPow63) {
      push_warning(warnings, label + ": timeline window is too short for the given speed; skipped");
      continue;
    }
    const std::int64_t span_ns = safe_round_to_i64(span_value);
    const Timestamp source_in = ms_to_ns(source_begin);
    const Timestamp source_out =
        Timestamp{reversed ? saturating_sub_i64(source_in.count(), span_ns)
                           : saturating_add_i64(source_in.count(), span_ns)};

    ExpandedTrackClip exp;
    exp.spec = &clip_spec;
    exp.spec_index = index;
    exp.orig_start_ms = clip_spec.timeline_start_ms;
    exp.orig_end_ms = clip_spec.timeline_end_ms;
    exp.orig_dur_ms = dur_ms;
    exp.speed = speed;
    exp.reversed = reversed;
    exp.is_image = is_image;
    exp.timeline_start_ms = clip_spec.timeline_start_ms;
    exp.timeline_end_ms = clip_spec.timeline_end_ms;
    exp.source_in = source_in;
    exp.source_out = source_out;
    clip_id_to_idx.emplace(clip_spec.id, out.clips.size());
    out.clips.push_back(exp);
  }

  if (track_spec.transitions.empty()) {
    return out;
  }
  if (track_spec.kind != TrackKind::video) {
    push_warning(warnings, "track '" + track_spec.id +
                               "': transitions are only supported on video tracks; ignored");
    return out;
  }

  std::vector<ExpandedTransition> candidates;
  candidates.reserve(track_spec.transitions.size());
  std::vector<std::optional<std::size_t>> right_tr_for_clip(out.clips.size(), std::nullopt);
  std::vector<std::optional<std::size_t>> left_tr_for_clip(out.clips.size(), std::nullopt);

  for (const DraftTransition& tr : track_spec.transitions) {
    const std::string label = "track '" + track_spec.id + "' transition '" + tr.id + "'";
    if (tr.id.empty()) {
      push_warning(warnings, "track '" + track_spec.id + "' transition: empty id; skipped");
      continue;
    }
    if (!seen_global_transition_ids.insert(tr.id).second) {
      push_warning(warnings, label + ": duplicate id; skipped");
      continue;
    }
    if (tr.duration_ms <= 0) {
      push_warning(warnings, label + ": duration must be > 0; skipped");
      continue;
    }
    const auto from_it = clip_id_to_idx.find(tr.from_clip);
    const auto to_it = clip_id_to_idx.find(tr.to_clip);
    if (from_it == clip_id_to_idx.end() || to_it == clip_id_to_idx.end()) {
      push_warning(warnings, label + ": from_clip or to_clip not found on track; skipped");
      continue;
    }
    const std::size_t from_idx = from_it->second;
    const std::size_t to_idx = to_it->second;
    if (from_idx == to_idx) {
      push_warning(warnings, label + ": from_clip and to_clip must differ; skipped");
      continue;
    }
    if (out.clips[from_idx].orig_end_ms != out.clips[to_idx].orig_start_ms) {
      push_warning(warnings, label + ": from_clip and to_clip are not logically adjacent; skipped");
      continue;
    }
    if (right_tr_for_clip[from_idx].has_value() || left_tr_for_clip[to_idx].has_value()) {
      push_warning(warnings, label + ": duplicate transition on clip boundary; skipped");
      continue;
    }

    double alignment = 0.5;
    if (!std::isfinite(tr.alignment)) {
      push_warning(warnings, label + ": non-finite alignment; using 0.5");
    } else {
      if (tr.alignment < 0.0 || tr.alignment > 1.0) {
        push_warning(warnings, label + ": alignment clamped to [0, 1]");
      }
      alignment = std::clamp(tr.alignment, 0.0, 1.0);
    }

    ExpandedTransition et;
    et.spec = &tr;
    et.from_idx = from_idx;
    et.to_idx = to_idx;
    et.alignment = alignment;

    if (tr.layout == TransitionLayout::ripple) {
      const std::int64_t max_dur =
          std::min(out.clips[from_idx].orig_dur_ms, out.clips[to_idx].orig_dur_ms);
      std::int64_t eff = tr.duration_ms;
      if (eff > max_dur) {
        push_warning(warnings, label + ": ripple duration " + std::to_string(eff) +
                                   "ms exceeds adjacent clip duration; clamped to " +
                                   std::to_string(max_dur) + "ms");
        eff = max_dur;
      }
      et.effective_dur_ms = eff;
    } else {
      std::int64_t pre = safe_round_to_i64(static_cast<double>(tr.duration_ms) * alignment);
      pre = std::clamp<std::int64_t>(pre, 0, tr.duration_ms);
      std::int64_t post = saturating_sub_i64(tr.duration_ms, pre);
      if (pre > out.clips[from_idx].orig_dur_ms) {
        push_warning(warnings, label + ": handle pre window exceeds from_clip duration; clamped");
        pre = out.clips[from_idx].orig_dur_ms;
      }
      if (post > out.clips[to_idx].orig_dur_ms) {
        push_warning(warnings, label + ": handle post window exceeds to_clip duration; clamped");
        post = out.clips[to_idx].orig_dur_ms;
      }
      et.pre_ms = pre;
      et.post_ms = post;
      et.effective_dur_ms = saturating_add_i64(pre, post);
    }

    if (et.effective_dur_ms <= 0) {
      push_warning(warnings, label + ": effective duration <= 0; skipped");
      continue;
    }

    const std::size_t cand_idx = candidates.size();
    candidates.push_back(et);
    right_tr_for_clip[from_idx] = cand_idx;
    left_tr_for_clip[to_idx] = cand_idx;
  }

  // 防单轨 3 路交叠：同一片段左右两端同时存在转场时，按比例裁剪使两交叠区互不侵占。
  for (std::size_t i = 0; i < out.clips.size(); ++i) {
    if (!left_tr_for_clip[i].has_value() || !right_tr_for_clip[i].has_value()) {
      continue;
    }
    ExpandedTransition& left_tr = candidates[*left_tr_for_clip[i]];
    ExpandedTransition& right_tr = candidates[*right_tr_for_clip[i]];
    const std::int64_t consume_l =
        (left_tr.spec->layout == TransitionLayout::ripple) ? left_tr.effective_dur_ms : left_tr.post_ms;
    const std::int64_t consume_r =
        (right_tr.spec->layout == TransitionLayout::ripple) ? right_tr.effective_dur_ms : right_tr.pre_ms;
    const std::int64_t avail = out.clips[i].orig_dur_ms;
    if (saturating_add_i64(consume_l, consume_r) > avail) {
      push_warning(warnings, "track '" + track_spec.id + "' clip '" + out.clips[i].spec->id +
                                 "': adjacent transitions overlap; clamped to prevent 3-way overlap");
      const double total = static_cast<double>(consume_l) + static_cast<double>(consume_r);
      const std::int64_t new_l = std::clamp<std::int64_t>(
          safe_round_to_i64(std::floor(static_cast<double>(avail) *
                                       static_cast<double>(consume_l) / total)),
          0, avail);
      const std::int64_t new_r = saturating_sub_i64(avail, new_l);
      if (left_tr.spec->layout == TransitionLayout::ripple) {
        left_tr.effective_dur_ms = new_l;
      } else {
        left_tr.post_ms = new_l;
        left_tr.effective_dur_ms = saturating_add_i64(left_tr.pre_ms, left_tr.post_ms);
      }
      if (right_tr.spec->layout == TransitionLayout::ripple) {
        right_tr.effective_dur_ms = new_r;
      } else {
        right_tr.pre_ms = new_r;
        right_tr.effective_dur_ms = saturating_add_i64(right_tr.pre_ms, right_tr.post_ms);
      }
    }
  }

  // 按原始剪辑点升序应用展开，确保 ripple 偏移与 handle 窗口完全确定。
  std::stable_sort(candidates.begin(), candidates.end(),
                   [&](const ExpandedTransition& a, const ExpandedTransition& b) {
                     if (out.clips[a.from_idx].orig_end_ms != out.clips[b.from_idx].orig_end_ms) {
                       return out.clips[a.from_idx].orig_end_ms < out.clips[b.from_idx].orig_end_ms;
                     }
                     return a.from_idx < b.from_idx;
                   });

  for (const ExpandedTransition& et : candidates) {
    if (et.effective_dur_ms <= 0) {
      push_warning(warnings, "track '" + track_spec.id + "' transition '" + et.spec->id +
                                 "': clamped to 0ms; skipped");
      continue;
    }

    ExpandedTrackClip& from = out.clips[et.from_idx];
    ExpandedTrackClip& to = out.clips[et.to_idx];
    if (et.spec->layout == TransitionLayout::ripple) {
      const std::int64_t to_orig_start = to.orig_start_ms;
      for (std::size_t k = 0; k < out.clips.size(); ++k) {
        if (k == et.to_idx || (k != et.from_idx && out.clips[k].orig_start_ms >= to_orig_start)) {
          out.clips[k].timeline_start_ms = std::max<std::int64_t>(
              0, saturating_sub_i64(out.clips[k].timeline_start_ms, et.effective_dur_ms));
          out.clips[k].timeline_end_ms = std::max<std::int64_t>(
              saturating_add_i64(out.clips[k].timeline_start_ms, 1),
              saturating_sub_i64(out.clips[k].timeline_end_ms, et.effective_dur_ms));
        }
      }
    } else {
      const auto merge_overflow = [](core::EdgeOverflowPolicy current,
                                     core::EdgeOverflowPolicy incoming) noexcept {
        return incoming != core::EdgeOverflowPolicy::transparent ? incoming : current;
      };
      if (et.post_ms > 0) {
        from.timeline_end_ms = saturating_add_i64(from.timeline_end_ms, et.post_ms);
        const Timestamp post_ns = ms_to_ns(et.post_ms);
        if (from.is_image) {
          from.source_out = Timestamp{saturating_add_i64(from.source_out.count(), post_ns.count())};
        } else {
          const double signed_rate = from.reversed ? -from.speed : from.speed;
          const std::int64_t delta_ns =
              safe_round_to_i64(static_cast<double>(post_ns.count()) * signed_rate);
          from.source_out = Timestamp{saturating_add_i64(from.source_out.count(), delta_ns)};
        }
        from.overflow_policy = merge_overflow(from.overflow_policy, et.spec->overflow);
      }
      if (et.pre_ms > 0) {
        to.timeline_start_ms = saturating_sub_i64(to.timeline_start_ms, et.pre_ms);
        const Timestamp pre_ns = ms_to_ns(et.pre_ms);
        if (to.is_image) {
          to.source_out = Timestamp{saturating_add_i64(to.source_out.count(), pre_ns.count())};
        } else {
          const double signed_rate = to.reversed ? -to.speed : to.speed;
          const std::int64_t delta_ns =
              safe_round_to_i64(static_cast<double>(pre_ns.count()) * signed_rate);
          to.source_in = Timestamp{saturating_sub_i64(to.source_in.count(), delta_ns)};
        }
        to.overflow_policy = merge_overflow(to.overflow_policy, et.spec->overflow);
      }
    }

    // 伴随音频自动施加不低于转场时长的交叉淡入/淡出底线，保证音画同步与零爆音。
    if (!from.is_image && from.spec->has_audio) {
      from.transition_fade_out_ms = std::max(from.transition_fade_out_ms, et.effective_dur_ms);
    }
    if (!to.is_image && to.spec->has_audio) {
      to.transition_fade_in_ms = std::max(to.transition_fade_in_ms, et.effective_dur_ms);
    }
    out.transitions.push_back(et);
  }

  return out;
}

core::AnimatedEffectParams compile_animated_effect_params(const DraftEffectParams& dep) {
  core::AnimatedEffectParams out;
  out.bypass = dep.bypass;
  out.args.reserve(dep.args.size());
  for (const auto& [name, val] : dep.args) {
    out.args.push_back(core::NamedAnimParam{name, val});
  }
  return out;
}

}  // namespace

// ---------- DraftIdRegistry ----------

AssetId DraftIdRegistry::intern_asset(std::string_view asset_id) {
  std::string key(asset_id);
  if (const auto it = assets_.find(key); it != assets_.end()) {
    return it->second;
  }
  const AssetId id = next_asset_id_++;
  assets_.emplace(std::move(key), id);
  return id;
}

TrackId DraftIdRegistry::intern_track(std::string_view scoped_track_key) {
  std::string key(scoped_track_key);
  if (const auto it = tracks_.find(key); it != tracks_.end()) {
    return it->second;
  }
  const TrackId id = next_track_id_++;
  tracks_.emplace(std::move(key), id);
  return id;
}

ClipId DraftIdRegistry::intern_clip(std::string_view scoped_clip_key) {
  std::string key(scoped_clip_key);
  if (const auto it = clips_.find(key); it != clips_.end()) {
    return it->second;
  }
  const ClipId id = next_clip_id_++;
  clips_.emplace(std::move(key), id);
  return id;
}

EffectId DraftIdRegistry::intern_effect(std::string_view effect_id) {
  std::string key(effect_id);
  if (const auto it = effects_.find(key); it != effects_.end()) {
    return it->second;
  }
  const EffectId id = next_effect_id_++;
  effects_.emplace(std::move(key), id);
  return id;
}

std::optional<AssetId> DraftIdRegistry::find_asset(std::string_view asset_id) const {
  const auto it = assets_.find(std::string(asset_id));
  return it == assets_.end() ? std::nullopt : std::optional<AssetId>(it->second);
}

std::optional<TrackId> DraftIdRegistry::find_track(std::string_view scoped_track_key) const {
  const auto it = tracks_.find(std::string(scoped_track_key));
  return it == tracks_.end() ? std::nullopt : std::optional<TrackId>(it->second);
}

std::optional<ClipId> DraftIdRegistry::find_clip(std::string_view scoped_clip_key) const {
  const auto it = clips_.find(std::string(scoped_clip_key));
  return it == clips_.end() ? std::nullopt : std::optional<ClipId>(it->second);
}

std::optional<EffectId> DraftIdRegistry::find_effect(std::string_view effect_id) const {
  const auto it = effects_.find(std::string(effect_id));
  return it == effects_.end() ? std::nullopt : std::optional<EffectId>(it->second);
}

namespace {

std::string format_scoped_registry_key(std::string_view key) {
  std::string out;
  out.reserve(key.size());
  for (const char ch : key) {
    if (ch == '\0') {
      if (!out.empty()) {
        out.push_back('/');
      }
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

}  // namespace

std::optional<std::string> DraftIdRegistry::find_asset_name(AssetId id) const {
  for (const auto& [name, mapped] : assets_) {
    if (mapped == id) {
      return name;
    }
  }
  return std::nullopt;
}

std::optional<std::string> DraftIdRegistry::find_track_name(TrackId id) const {
  for (const auto& [key, mapped] : tracks_) {
    if (mapped == id) {
      return format_scoped_registry_key(key);
    }
  }
  return std::nullopt;
}

std::optional<std::string> DraftIdRegistry::find_clip_name(ClipId id) const {
  for (const auto& [key, mapped] : clips_) {
    if (mapped == id) {
      return format_scoped_registry_key(key);
    }
  }
  return std::nullopt;
}

std::optional<std::string> DraftIdRegistry::find_effect_name(EffectId id) const {
  for (const auto& [name, mapped] : effects_) {
    if (mapped == id) {
      return name;
    }
  }
  return std::nullopt;
}

std::string DraftIdRegistry::make_track_key(std::string_view scope, std::string_view track_id) {
  if (scope.empty()) {
    return std::string(track_id);
  }
  std::string key;
  key.reserve(scope.size() + 1U + track_id.size());
  key.append(scope);
  key.push_back('\0');
  key.append(track_id);
  return key;
}

std::string DraftIdRegistry::make_clip_key(std::string_view scope, std::string_view track_id,
                                           std::string_view clip_id) {
  std::string key;
  key.reserve((scope.empty() ? 0U : scope.size() + 1U) + track_id.size() + 1U + clip_id.size());
  if (!scope.empty()) {
    key.append(scope);
    key.push_back('\0');
  }
  key.append(track_id);
  key.push_back('\0');
  key.append(clip_id);
  return key;
}

// ---------- parse_draft / serialize_draft / apply_params_patch / compile_draft / load_draft ----------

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
      try {
        ar_w = std::stod(aspect_str->substr(0U, colon));
        ar_h = std::stod(aspect_str->substr(colon + 1U));
      } catch (...) {
        return ErrorCode::invalid_argument;
      }
      if (!std::isfinite(ar_w) || !std::isfinite(ar_h) || ar_w <= 0.0 || ar_h <= 0.0) {
        return ErrorCode::invalid_argument;
      }
    }
    auto round_even = [](double v) -> std::uint32_t {
      const auto n = static_cast<std::uint32_t>(std::llround(std::max(2.0, v)));
      return std::max<std::uint32_t>(2U, (n + 1U) & ~1U);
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
    json entry = json{{"path", asset.path}};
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

    const std::uint32_t default_layer =
        (track.kind == TrackKind::video) ? static_cast<std::uint32_t>(track_idx) : 0U;
    json clips_arr = json::array();
    for (const DraftClip& clip : track.clips) {
      ++clip_id_counts[clip.id];
      json clip_obj = json::object();
      clip_obj["id"] = clip.id;
      clip_obj["type"] = clip_kind_name(clip.kind);
      clip_obj["asset"] = clip.asset_id;
      if (clip.layer != default_layer) {
        clip_obj["layer"] = clip.layer;
      }
      clip_obj["timeline"] = json{{"start", clip.timeline_start_ms}, {"end", clip.timeline_end_ms}};
      if (clip.kind != ClipKind::image) {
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
      if (!clip.effects.empty()) {
        json fx_arr = json::array();
        for (const DraftClipEffect& fx : clip.effects) {
          fx_arr.push_back(json{{"id", fx.id}, {"asset", fx.asset_id}});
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
        if (!entry.empty()) {
          const bool unique_id = clip_id_counts[clip_id] <= 1U;
          const std::string out_key = unique_id ? clip_id : (track_id + "/" + clip_id);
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
          json args_obj = json::object();
          for (const auto& [arg_name, anim_val] : ep.args) {
            args_obj[arg_name] = serialize_anim_value_json(anim_val);
          }
          entry["args"] = std::move(args_obj);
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

namespace {

void populate_track_audio_params(EffectParams& out, TrackId track_id, const DraftTrackParams& tp) {
  if (tp != DraftTrackParams{}) {
    out.set_track_audio(track_id, core::AnimatedTrackAudioParams{tp.volume, tp.mute});
  }
}

void populate_clip_effect_params(EffectParams& out, TrackId track_id, ClipId clip_id,
                                 TrackKind track_kind, const DraftClipParams& cp,
                                 const DraftCanvas& canvas, bool is_image,
                                 std::int64_t effective_fade_in_ms,
                                 std::int64_t effective_fade_out_ms) {
  if (track_kind == TrackKind::video && clip_has_visual_override(cp)) {
    out.set(track_id, clip_id, compile_animated_layer_params(cp, canvas));
  }
  const bool need_clip_audio_entry =
      !is_image &&
      (clip_has_audio_override(cp) || effective_fade_in_ms > 0 || effective_fade_out_ms > 0);
  if (need_clip_audio_entry) {
    out.set_clip_audio(track_id, clip_id,
                       core::AnimatedClipAudioParams{cp.volume, cp.mute, effective_fade_in_ms,
                                                     effective_fade_out_ms});
  }
}

void populate_effect_entry(EffectParams& out, EffectId effect_id, const DraftEffectParams& dep) {
  if (dep != DraftEffectParams{}) {
    out.set_effect(effect_id, compile_animated_effect_params(dep));
  }
}

}  // namespace

Expected<LoadResult> compile_draft(const DraftDocument& document, const PathResolver& paths,
                                   AssetOpener& opener, DraftIdRegistry* id_registry) {
  if (!document.media || !document.topology) {
    return ErrorCode::invalid_argument;
  }
  const DraftMediaSpec& media = *document.media;
  const DraftTopology& topology = *document.topology;
  const DraftParams empty_params{};
  const DraftParams& params = document.params ? *document.params : empty_params;

  if (media.canvas.width == 0U || media.canvas.height == 0U) {
    return ErrorCode::invalid_argument;
  }

  LoadResult result;
  result.document = document;
  result.canvas_width = media.canvas.width;
  result.canvas_height = media.canvas.height;

  DraftIdRegistry local_registry;
  DraftIdRegistry& registry = id_registry != nullptr ? *id_registry : local_registry;

  // L3：解析素材相对路径并打开素材。
  std::unordered_set<std::string> seen_asset_ids;
  for (const auto& [asset_key, asset] : media.assets) {
    const std::string& id = asset.id.empty() ? asset_key : asset.id;
    if (id.empty()) {
      result.warnings.push_back("asset: empty id; skipped");
      continue;
    }
    if (!seen_asset_ids.insert(id).second) {
      result.warnings.push_back("asset '" + id + "': duplicate id; skipped");
      continue;
    }
    const auto resolved = paths.resolve(asset.path);
    if (!resolved) {
      result.warnings.push_back("asset '" + id + "': path must be a relative POSIX path");
      continue;
    }
    const core::Status opened = opener.open(id, resolved.value());
    if (!opened.ok()) {
      result.warnings.push_back("asset '" + id + "': cannot open '" + resolved.value() + "'");
      continue;
    }
    const AssetId runtime_id = registry.intern_asset(id);
    result.assets.emplace(id, runtime_id);
    result.asset_paths.emplace(runtime_id, resolved.value());
    result.asset_bindings.emplace(
        runtime_id, DraftAssetBinding{runtime_id, id, resolved.value(),
                                      /*is_logical_effect_package=*/false, /*logical_id=*/{}});
    DraftAssetIdtBinding binding;
    bool has_binding = false;
    if (asset.idt.has_value() && !asset.idt->lut_path.empty()) {
      const auto resolved_lut = paths.resolve(asset.idt->lut_path);
      if (!resolved_lut) {
        result.warnings.push_back("asset '" + id + "'.idt.lut: path must be a relative POSIX path");
      } else {
        binding.resolved_lut_path = resolved_lut.value();
        binding.output_transfer = asset.idt->output_transfer;
        binding.output_primaries = asset.idt->output_primaries;
        has_binding = true;
      }
    }
    if (asset.color_override.has_value() && !asset.color_override->empty()) {
      binding.color_override = asset.color_override;
      has_binding = true;
    }
    if (has_binding) {
      result.asset_idts.emplace(runtime_id, std::move(binding));
    }
  }

  // L2 + L1：编译轨道、片段、声明式转场展开与参数快照。
  std::unordered_set<std::string> seen_track_ids;
  std::unordered_set<std::string> seen_transition_ids;
  for (const DraftTrack& track_spec : topology.tracks) {
    if (track_spec.id.empty()) {
      result.warnings.push_back("track: empty id; skipped");
      continue;
    }
    if (!seen_track_ids.insert(track_spec.id).second) {
      result.warnings.push_back("track '" + track_spec.id + "': duplicate id; skipped");
      continue;
    }

    const TrackId track =
        registry.intern_track(DraftIdRegistry::make_track_key({}, track_spec.id));
    result.track_ids.emplace(track_spec.id, track);
    result.track_kinds.emplace(track, track_spec.kind);
    result.track_order.push_back(track);

    const DraftTrackParams& tp = params.track_params(track_spec.id);
    populate_track_audio_params(result.effect_params, track, tp);
    const bool track_static_zero = (tp.volume.is_constant() && tp.volume.constant <= 0.0);
    const double raw_track_vol = tp.volume.is_constant() ? tp.volume.constant : 1.0;
    const float track_volume = (!std::isfinite(raw_track_vol) || raw_track_vol <= 0.0)
                                   ? 0.0F
                                   : static_cast<float>(raw_track_vol);

    const TrackExpansionResult expanded =
        expand_track_clips_and_transitions(track_spec, seen_transition_ids, &result.warnings);

    std::vector<ClipId> expanded_clip_ids(expanded.clips.size(), ClipId{0});
    for (std::size_t idx = 0; idx < expanded.clips.size(); ++idx) {
      const ExpandedTrackClip& exp = expanded.clips[idx];
      const DraftClip& clip_spec = *exp.spec;
      const std::string label =
          "track '" + track_spec.id + "' clip #" + std::to_string(exp.spec_index);

      const auto asset_it = result.assets.find(clip_spec.asset_id);
      const bool offline = (asset_it == result.assets.end());
      if (offline) {
        result.warnings.push_back(label + ": asset '" + clip_spec.asset_id +
                                  "' is unavailable; clip kept offline");
      }

      const DraftClipParams& cp = params.clip_params(track_spec.id, clip_spec.id);
      const bool clip_static_zero = (cp.volume.is_constant() && cp.volume.constant <= 0.0);
      const bool strip_audio = exp.is_image ||
                               (clip_spec.kind == ClipKind::video && !clip_spec.has_audio) ||
                               track_static_zero || clip_static_zero;
      float volume = 0.0F;
      if (!strip_audio) {
        const double raw_clip_vol = cp.volume.is_constant() ? cp.volume.constant : 1.0;
        volume = (!std::isfinite(raw_clip_vol) || raw_clip_vol <= 0.0)
                     ? 0.0F
                     : static_cast<float>(raw_clip_vol) * track_volume;
      }
      const std::int64_t effective_fade_in_ms =
          exp.is_image ? 0 : std::max(cp.fade_in_ms, exp.transition_fade_in_ms);
      const std::int64_t effective_fade_out_ms =
          exp.is_image ? 0 : std::max(cp.fade_out_ms, exp.transition_fade_out_ms);
      const Timestamp fade_in =
          effective_fade_in_ms > 0 ? ms_to_ns(effective_fade_in_ms) : Timestamp{0};
      const Timestamp fade_out =
          effective_fade_out_ms > 0 ? ms_to_ns(effective_fade_out_ms) : Timestamp{0};

      Clip clip;
      clip.id = registry.intern_clip(
          DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
      clip.track = track;
      clip.asset_id = offline ? AssetId{0} : asset_it->second;
      clip.layer = clip_spec.layer;
      clip.timeline_start = ms_to_ns(exp.timeline_start_ms);
      clip.source_in = exp.source_in;
      clip.source_out = exp.source_out;
      clip.speed = exp.speed;
      clip.preserve_pitch = exp.is_image ? true : clip_spec.preserve_pitch;
      clip.reversed = exp.reversed;
      clip.volume = exp.is_image ? 0.0F : volume;
      clip.fade_in = exp.is_image ? Timestamp{0} : fade_in;
      clip.fade_out = exp.is_image ? Timestamp{0} : fade_out;
      clip.offline = offline;
      clip.is_image = exp.is_image;
      clip.overflow_policy = exp.overflow_policy;

      const core::Status added = result.timeline.add_clip(clip);
      if (!added.ok()) {
        result.warnings.push_back(label + ": timeline rejected clip; skipped");
        continue;
      }
      expanded_clip_ids[idx] = clip.id;

      populate_clip_effect_params(result.effect_params, track, clip.id, track_spec.kind, cp,
                                  media.canvas, exp.is_image, effective_fade_in_ms,
                                  effective_fade_out_ms);

      if (track_spec.kind == TrackKind::video && !clip_spec.effects.empty()) {
        std::vector<core::ClipEffectSpec> compiled_fx;
        compiled_fx.reserve(clip_spec.effects.size());
        for (const DraftClipEffect& fx : clip_spec.effects) {
          if (fx.id.empty() || fx.asset_id.empty()) {
            continue;
          }
          const EffectId effect_id = registry.intern_effect(fx.id);
          result.effect_ids.emplace(fx.id, effect_id);

          AssetId package_asset_id = 0;
          if (const auto opened_it = result.assets.find(fx.asset_id);
              opened_it != result.assets.end()) {
            package_asset_id = opened_it->second;
          } else if (seen_asset_ids.count(fx.asset_id) > 0U) {
            result.warnings.push_back("clip effect '" + fx.id + "': effect package asset '" +
                                      fx.asset_id + "' is unavailable; skipped");
            continue;
          } else {
            package_asset_id = registry.intern_asset(fx.asset_id);
            result.asset_bindings.emplace(
                package_asset_id,
                DraftAssetBinding{package_asset_id, fx.asset_id, /*resolved_path=*/{},
                                  /*is_logical_effect_package=*/true, /*logical_id=*/fx.asset_id});
            result.logical_effect_packages.emplace(package_asset_id, fx.asset_id);
          }

          core::ClipEffectSpec spec;
          spec.kind = "yafx";
          spec.instance_id = effect_id;
          spec.package_asset_id = package_asset_id;
          compiled_fx.push_back(std::move(spec));
          populate_effect_entry(result.effect_params, effect_id, params.effect_params(fx.id));
        }
        if (!compiled_fx.empty()) {
          result.clip_effects.emplace(clip.id, std::move(compiled_fx));
        }
      }
    }

    if (!expanded.transitions.empty()) {
      core::TrackModifierSpec& modifier = result.track_modifiers[track];
      modifier.transitions.reserve(expanded.transitions.size());
      for (const ExpandedTransition& et : expanded.transitions) {
        const ClipId from_id = expanded_clip_ids[et.from_idx];
        const ClipId to_id = expanded_clip_ids[et.to_idx];
        if (from_id == 0 || to_id == 0) {
          continue;
        }
        const DraftTransition& tr = *et.spec;
        const EffectId effect_id = registry.intern_effect(tr.id);
        result.effect_ids.emplace(tr.id, effect_id);

        AssetId package_asset_id = 0;
        std::string mode = "cross_dissolve";
        if (!tr.asset_id.empty() && tr.asset_id != "cross_dissolve") {
          if (const auto opened_it = result.assets.find(tr.asset_id);
              opened_it != result.assets.end()) {
            package_asset_id = opened_it->second;
            mode = "yafx";
          } else if (seen_asset_ids.count(tr.asset_id) > 0U) {
            result.warnings.push_back("transition '" + tr.id + "': effect package asset '" +
                                      tr.asset_id + "' is unavailable; falling back to cross_dissolve");
          } else {
            // 未在 L3 assets{} 声明：按逻辑注册 package_id 绑定，交由宿主经 EffectPackageRegistry 解析。
            package_asset_id = registry.intern_asset(tr.asset_id);
            result.asset_bindings.emplace(
                package_asset_id,
                DraftAssetBinding{package_asset_id, tr.asset_id, /*resolved_path=*/{},
                                  /*is_logical_effect_package=*/true, /*logical_id=*/tr.asset_id});
            result.logical_effect_packages.emplace(package_asset_id, tr.asset_id);
            mode = "yafx";
          }
        }

        core::TransitionBindingSpec binding;
        binding.from_clip = from_id;
        binding.to_clip = to_id;
        binding.instance_id = effect_id;
        binding.package_asset_id = package_asset_id;
        binding.mode = std::move(mode);
        modifier.transitions.push_back(std::move(binding));

        populate_effect_entry(result.effect_params, effect_id, params.effect_params(tr.id));
      }
      if (modifier.transitions.empty()) {
        result.track_modifiers.erase(track);
      }
    }
  }

  return Expected<LoadResult>(std::move(result));
}

EffectParams build_effect_params(const DraftDocument& document,
                                 const DraftIdRegistry& id_registry) {
  EffectParams out;
  if (!document.media || !document.topology || !document.params) {
    return out;
  }
  const DraftCanvas& canvas = document.media->canvas;
  const DraftTopology& topology = *document.topology;
  const DraftParams& params = *document.params;

  std::unordered_set<std::string> seen_track_ids;
  std::unordered_set<std::string> seen_transition_ids;
  for (const DraftTrack& track_spec : topology.tracks) {
    if (track_spec.id.empty() || !seen_track_ids.insert(track_spec.id).second) {
      continue;
    }
    const auto track_id = id_registry.find_track(DraftIdRegistry::make_track_key({}, track_spec.id));
    if (!track_id) {
      continue;
    }
    populate_track_audio_params(out, *track_id, params.track_params(track_spec.id));

    const TrackExpansionResult expanded =
        expand_track_clips_and_transitions(track_spec, seen_transition_ids, nullptr);
    for (const ExpandedTrackClip& exp : expanded.clips) {
      const DraftClip& clip_spec = *exp.spec;
      const DraftClipParams& cp = params.clip_params(track_spec.id, clip_spec.id);
      const auto clip_id =
          id_registry.find_clip(DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
      if (!clip_id) {
        continue;
      }
      const std::int64_t effective_fade_in_ms =
          exp.is_image ? 0 : std::max(cp.fade_in_ms, exp.transition_fade_in_ms);
      const std::int64_t effective_fade_out_ms =
          exp.is_image ? 0 : std::max(cp.fade_out_ms, exp.transition_fade_out_ms);
      populate_clip_effect_params(out, *track_id, *clip_id, track_spec.kind, cp, canvas,
                                  exp.is_image, effective_fade_in_ms, effective_fade_out_ms);
    }
  }

  for (const auto& [effect_key, dep] : params.effects) {
    const auto effect_id = id_registry.find_effect(effect_key);
    if (!effect_id) {
      continue;
    }
    populate_effect_entry(out, *effect_id, dep);
  }
  return out;
}

bool draft_audio_params_equal(const DraftDocument& prev, const DraftDocument& next) noexcept {
  const DraftParams empty_params{};
  const DraftParams& p = prev.params ? *prev.params : empty_params;
  const DraftParams& n = next.params ? *next.params : empty_params;
  if (p.tracks != n.tracks) {
    return false;
  }
  const auto clip_audio_eq = [](const DraftClipParams& a, const DraftClipParams& b) noexcept {
    return a.volume == b.volume && a.mute == b.mute && a.fade_in_ms == b.fade_in_ms &&
           a.fade_out_ms == b.fade_out_ms;
  };
  for (const auto& [key, a] : p.clips) {
    if (!clip_audio_eq(a, n.clip_params(key.first, key.second))) {
      return false;
    }
  }
  for (const auto& [key, b] : n.clips) {
    if (!clip_audio_eq(p.clip_params(key.first, key.second), b)) {
      return false;
    }
  }
  return true;
}

Expected<LoadResult> load_draft(std::string_view text, const PathResolver& paths,
                                AssetOpener& opener, DraftIdRegistry* id_registry) {
  auto parsed = parse_draft(text);
  if (!parsed) {
    return parsed.error();
  }
  auto compiled = compile_draft(parsed.value().document, paths, opener, id_registry);
  if (!compiled) {
    return compiled.error();
  }
  std::vector<std::string> merged_warnings = std::move(parsed.value().warnings);
  merged_warnings.insert(merged_warnings.end(),
                         std::make_move_iterator(compiled.value().warnings.begin()),
                         std::make_move_iterator(compiled.value().warnings.end()));
  compiled.value().warnings = std::move(merged_warnings);
  return compiled;
}

}  // namespace yacut::draft
