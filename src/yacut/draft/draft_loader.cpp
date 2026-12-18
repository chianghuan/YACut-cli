// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_loader.hpp"

// 异常可能被关闭（Android -fno-exceptions）：解析一律走非抛出重载，字段访问
// 全部经过本文件的类型检查助手。
#if !defined(__cpp_exceptions) && !defined(__EXCEPTIONS) && !defined(_CPPUNWIND)
#define JSON_NOEXCEPTION 1
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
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

Timestamp ms_to_ns(std::int64_t ms) noexcept {
  return Timestamp{static_cast<std::int64_t>(ms * 1'000'000)};
}

void push_warning(std::vector<std::string>* warnings, std::string msg) {
  if (warnings != nullptr) {
    warnings->push_back(std::move(msg));
  }
}

// ---------- 三段式 JSON -> DraftDocument 解析 ----------

std::uint32_t parse_version(const json& root, std::vector<std::string>& warnings) {
  if (find_field(root, "version") == nullptr) {
    return 2U;
  }
  const auto version = read_int(root, "version");
  if (!version) {
    warnings.push_back("version must be an integer; assuming 2");
    return 2U;
  }
  if (*version < 1) {
    warnings.push_back("draft version " + std::to_string(*version) + " is invalid; assuming 2");
    return 2U;
  }
  const std::int64_t capped =
      std::min<std::int64_t>(*version, std::numeric_limits<std::uint32_t>::max());
  return static_cast<std::uint32_t>(capped);
}

// L3：assets 对象 Map（支持 "a1": "media/a.mp4" 简写与 "a1": {"path": "media/a.mp4"} 对象写法）。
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
      media.assets.emplace(id, DraftAsset{id, val.get<std::string>()});
      continue;
    }
    if (val.is_object()) {
      const auto path = read_string(val, "path");
      if (!path) {
        warnings.push_back("asset '" + id + "': missing or invalid path; skipped");
        continue;
      }
      media.assets.emplace(id, DraftAsset{id, *path});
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
  clip.reversed = reversed;
  clip.has_audio = has_audio;

  out_track.clips.push_back(std::move(clip));
}

void parse_tracks(const json& root, DraftTopology& topology, std::vector<std::string>& warnings) {
  const json* tracks = find_field(root, "tracks");
  if (tracks == nullptr || !tracks->is_array()) {
    return;
  }

  topology.tracks.reserve(tracks->size());
  std::unordered_set<std::string> seen_track_ids;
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
    topology.tracks.push_back(std::move(track));
  }
}

// ---------- L1：顶层 params 对象解析与 RFC 7396 Merge Patch ----------

std::optional<core::AnimTrack<double>> parse_anim_double(const json& field, double default_val,
                                                         bool clamp_non_negative,
                                                         const std::string& label,
                                                         std::vector<std::string>* warnings) {
  if (field.is_null()) {
    return core::AnimTrack<double>(default_val);
  }
  if (field.is_number()) {
    const double raw = field.get<double>();
    if (!std::isfinite(raw)) {
      push_warning(warnings, label + ": non-finite number ignored");
      return std::nullopt;
    }
    const double v = (clamp_non_negative && raw < 0.0) ? 0.0 : raw;
    return core::AnimTrack<double>(v);
  }
  if (field.is_object()) {
    const json* kfs = find_field(field, "keyframes");
    if (kfs == nullptr || !kfs->is_array()) {
      push_warning(warnings, label + ": keyframe object must contain a keyframes array; ignored");
      return std::nullopt;
    }
    std::vector<core::AnimKeyframe<double>> frames;
    frames.reserve(kfs->size());
    for (std::size_t i = 0; i < kfs->size(); ++i) {
      const json& item = (*kfs)[i];
      if (!item.is_object()) {
        push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]: must be an object; skipped");
        continue;
      }
      const json* t_field = find_field(item, "t");
      const json* v_field = find_field(item, "v");
      if (t_field == nullptr || !t_field->is_number() || v_field == nullptr || !v_field->is_number()) {
        push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]: missing numeric t/v; skipped");
        continue;
      }
      const double t_val = t_field->get<double>();
      const double v_raw = v_field->get<double>();
      if (!std::isfinite(t_val) || !std::isfinite(v_raw)) {
        push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]: non-finite t/v; skipped");
        continue;
      }
      core::AnimKeyframe<double> kf;
      kf.t = t_val;
      kf.value = (clamp_non_negative && v_raw < 0.0) ? 0.0 : v_raw;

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
            push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]: unknown easing; using linear");
          }
        } else {
          push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]: easing must be a string; ignored");
        }
      }
      if (const json* ease_field = find_field(item, "ease"); ease_field != nullptr) {
        if (ease_field->is_array() && ease_field->size() == 4U &&
            (*ease_field)[0].is_number() && (*ease_field)[1].is_number() &&
            (*ease_field)[2].is_number() && (*ease_field)[3].is_number()) {
          kf.ease = {
              (*ease_field)[0].get<float>(),
              (*ease_field)[1].get<float>(),
              (*ease_field)[2].get<float>(),
              (*ease_field)[3].get<float>(),
          };
        } else {
          push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]: ease must be [x1,y1,x2,y2]; ignored");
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
          push_warning(warnings, label + ".keyframes[" + std::to_string(i) + "]." + key +
                                     ": must be [dt, dv]; ignored");
        }
      };
      read_handle("in_handle", kf.in_dt, kf.in_dv);
      read_handle("out_handle", kf.out_dt, kf.out_dv);
      frames.push_back(std::move(kf));
    }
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
  json arr = json::array();
  for (const core::AnimKeyframe<double>& kf : track.keyframes) {
    json item = json{{"t", kf.t}, {"v", kf.value}};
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
    arr.push_back(std::move(item));
  }
  return json{{"keyframes", std::move(arr)}};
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
  out.opacity = cp.opacity;
  out.crop_left = cp.crop_left;
  out.crop_top = cp.crop_top;
  out.crop_right = cp.crop_right;
  out.crop_bottom = cp.crop_bottom;
  return out;
}

bool clip_has_visual_override(const DraftClipParams& cp) noexcept {
  const DraftClipParams def{};
  return cp.transform != def.transform || cp.opacity != def.opacity ||
         cp.crop_left != def.crop_left || cp.crop_top != def.crop_top ||
         cp.crop_right != def.crop_right || cp.crop_bottom != def.crop_bottom;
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
  read_anim_field("opacity", 1.0, cp.opacity);
  read_anim_field("crop_left", 0.0, cp.crop_left);
  read_anim_field("crop_top", 0.0, cp.crop_top);
  read_anim_field("crop_right", 0.0, cp.crop_right);
  read_anim_field("crop_bottom", 0.0, cp.crop_bottom);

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
  const auto width = read_int(*canvas_object, "width");
  const auto height = read_int(*canvas_object, "height");
  if (!width || !height || *width <= 0 || *height <= 0 ||
      static_cast<std::uint64_t>(*width) > std::numeric_limits<std::uint32_t>::max() ||
      static_cast<std::uint64_t>(*height) > std::numeric_limits<std::uint32_t>::max()) {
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
  media->canvas.width = static_cast<std::uint32_t>(*width);
  media->canvas.height = static_cast<std::uint32_t>(*height);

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
    assets_obj[id] = json{{"path", asset.path}};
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
        if (clip.reversed) {
          clip_obj["reversed"] = true;
        }
        if (clip.kind == ClipKind::video && !clip.has_audio) {
          clip_obj["has_audio"] = false;
        }
      }
      clips_arr.push_back(std::move(clip_obj));
    }
    track_obj["clips"] = std::move(clips_arr);
    tracks_arr.push_back(std::move(track_obj));
  }
  root["tracks"] = std::move(tracks_arr);

  if (!params.tracks.empty() || !params.clips.empty()) {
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
    if (!params_obj.empty()) {
      root["params"] = std::move(params_obj);
    }
  }

  return indent < 0 ? root.dump() : root.dump(indent);
}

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
  }

  // L2 + L1：编译轨道、片段与参数快照。
  std::unordered_set<std::string> seen_track_ids;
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
    if (tp != DraftTrackParams{}) {
      result.effect_params.set_track_audio(
          track, core::AnimatedTrackAudioParams{tp.volume, tp.mute});
    }
    const bool track_static_zero = (tp.volume.is_constant() && tp.volume.constant <= 0.0);
    const double raw_track_vol = tp.volume.is_constant() ? tp.volume.constant : 1.0;
    const float track_volume =
        (!std::isfinite(raw_track_vol) || raw_track_vol <= 0.0) ? 0.0F : static_cast<float>(raw_track_vol);

    std::unordered_set<std::string> seen_clip_ids;
    for (std::size_t index = 0; index < track_spec.clips.size(); ++index) {
      const DraftClip& clip_spec = track_spec.clips[index];
      const std::string label = "track '" + track_spec.id + "' clip #" + std::to_string(index);

      if (clip_spec.id.empty()) {
        result.warnings.push_back(label + ": missing or empty id; skipped");
        continue;
      }
      if (!seen_clip_ids.insert(clip_spec.id).second) {
        result.warnings.push_back(label + ": duplicate id '" + clip_spec.id + "'; skipped");
        continue;
      }

      const bool is_image = (clip_spec.kind == ClipKind::image);
      const bool valid_kind =
          (track_spec.kind == TrackKind::video &&
           (clip_spec.kind == ClipKind::video || clip_spec.kind == ClipKind::image)) ||
          (track_spec.kind == TrackKind::audio && clip_spec.kind == ClipKind::audio);
      if (!valid_kind) {
        result.warnings.push_back(label + ": mismatched clip kind; skipped");
        continue;
      }
      if (clip_spec.timeline_start_ms < 0 ||
          clip_spec.timeline_end_ms <= clip_spec.timeline_start_ms) {
        result.warnings.push_back(label + ": invalid timeline window; skipped");
        continue;
      }

      const double speed = is_image ? 1.0 : (clip_spec.speed > 0.0 ? clip_spec.speed : 1.0);
      const bool reversed = is_image ? false : clip_spec.reversed;
      const std::int64_t source_begin = is_image ? 0 : clip_spec.source_in_ms;
      if (!is_image && source_begin < 0) {
        result.warnings.push_back(label + ": source.in < 0; skipped");
        continue;
      }

      const Timestamp window_ns = ms_to_ns(clip_spec.timeline_end_ms - clip_spec.timeline_start_ms);
      const double span_value = static_cast<double>(window_ns.count()) * speed;
      if (!(span_value >= 1.0) ||
          span_value > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
        result.warnings.push_back(label +
                                  ": timeline window is too short for the given speed; skipped");
        continue;
      }
      const auto span_ns = static_cast<std::int64_t>(std::llround(span_value));
      const Timestamp source_in = ms_to_ns(source_begin);
      const Timestamp source_out = Timestamp{source_in.count() + (reversed ? -span_ns : span_ns)};

      const auto asset_it = result.assets.find(clip_spec.asset_id);
      const bool offline = (asset_it == result.assets.end());
      if (offline) {
        result.warnings.push_back(label + ": asset '" + clip_spec.asset_id +
                                  "' is unavailable; clip kept offline");
      }

      const DraftClipParams& cp = params.clip_params(track_spec.id, clip_spec.id);
      const bool clip_static_zero = (cp.volume.is_constant() && cp.volume.constant <= 0.0);
      const bool strip_audio =
          is_image || (clip_spec.kind == ClipKind::video && !clip_spec.has_audio) ||
          track_static_zero || clip_static_zero;
      float volume = 0.0F;
      if (!strip_audio) {
        const double raw_clip_vol = cp.volume.is_constant() ? cp.volume.constant : 1.0;
        volume = (!std::isfinite(raw_clip_vol) || raw_clip_vol <= 0.0)
                     ? 0.0F
                     : static_cast<float>(raw_clip_vol) * track_volume;
      }
      const Timestamp fade_in = cp.fade_in_ms > 0 ? ms_to_ns(cp.fade_in_ms) : Timestamp{0};
      const Timestamp fade_out = cp.fade_out_ms > 0 ? ms_to_ns(cp.fade_out_ms) : Timestamp{0};

      Clip clip;
      clip.id = registry.intern_clip(
          DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
      clip.track = track;
      clip.asset_id = offline ? AssetId{0} : asset_it->second;
      clip.layer = clip_spec.layer;
      clip.timeline_start = ms_to_ns(clip_spec.timeline_start_ms);
      clip.source_in = source_in;
      clip.source_out = source_out;
      clip.speed = speed;
      clip.reversed = reversed;
      clip.volume = is_image ? 0.0F : volume;
      clip.fade_in = is_image ? Timestamp{0} : fade_in;
      clip.fade_out = is_image ? Timestamp{0} : fade_out;
      clip.offline = offline;
      clip.is_image = is_image;

      const core::Status added = result.timeline.add_clip(clip);
      if (!added.ok()) {
        result.warnings.push_back(label + ": timeline rejected clip; skipped");
        continue;
      }

      if (track_spec.kind == TrackKind::video && clip_has_visual_override(cp)) {
        result.effect_params.set(track, clip.id, compile_animated_layer_params(cp, media.canvas));
      }
      if (!is_image && clip_has_audio_override(cp)) {
        result.effect_params.set_clip_audio(
            track, clip.id,
            core::AnimatedClipAudioParams{cp.volume, cp.mute, cp.fade_in_ms, cp.fade_out_ms});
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

  for (const DraftTrack& track_spec : topology.tracks) {
    const auto track_id = id_registry.find_track(DraftIdRegistry::make_track_key({}, track_spec.id));
    if (!track_id) {
      continue;
    }
    const DraftTrackParams& tp = params.track_params(track_spec.id);
    if (tp != DraftTrackParams{}) {
      out.set_track_audio(*track_id, core::AnimatedTrackAudioParams{tp.volume, tp.mute});
    }
    for (const DraftClip& clip_spec : track_spec.clips) {
      const DraftClipParams& cp = params.clip_params(track_spec.id, clip_spec.id);
      const auto clip_id =
          id_registry.find_clip(DraftIdRegistry::make_clip_key({}, track_spec.id, clip_spec.id));
      if (!clip_id) {
        continue;
      }
      if (track_spec.kind == TrackKind::video && clip_has_visual_override(cp)) {
        out.set(*track_id, *clip_id, compile_animated_layer_params(cp, canvas));
      }
      if (clip_spec.kind != ClipKind::image && clip_has_audio_override(cp)) {
        out.set_clip_audio(
            *track_id, *clip_id,
            core::AnimatedClipAudioParams{cp.volume, cp.mute, cp.fade_in_ms, cp.fade_out_ms});
      }
    }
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
