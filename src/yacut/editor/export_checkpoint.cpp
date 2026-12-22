// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/export_checkpoint.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/core/dsp/loudness.hpp"
#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/editor/editor_content.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/effect/sha256.hpp"

namespace yacut::editor {
namespace {

using nlohmann::json;

void hash_bytes(effect::Sha256& h, const void* ptr, std::size_t len) noexcept {
  if (len == 0U || ptr == nullptr) {
    return;
  }
  h.update(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(ptr), len));
}

void hash_u8(effect::Sha256& h, std::uint8_t v) noexcept { hash_bytes(h, &v, 1U); }

void hash_bool(effect::Sha256& h, bool v) noexcept { hash_u8(h, v ? 1U : 0U); }

void hash_u32(effect::Sha256& h, std::uint32_t v) noexcept {
  const std::uint8_t buf[4] = {
      static_cast<std::uint8_t>(v & 0xFFU),
      static_cast<std::uint8_t>((v >> 8U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 16U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 24U) & 0xFFU),
  };
  h.update(std::span<const std::uint8_t>(buf, 4U));
}

void hash_u64(effect::Sha256& h, std::uint64_t v) noexcept {
  const std::uint8_t buf[8] = {
      static_cast<std::uint8_t>(v & 0xFFU),
      static_cast<std::uint8_t>((v >> 8U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 16U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 24U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 32U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 40U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 48U) & 0xFFU),
      static_cast<std::uint8_t>((v >> 56U) & 0xFFU),
  };
  h.update(std::span<const std::uint8_t>(buf, 8U));
}

void hash_i64(effect::Sha256& h, std::int64_t v) noexcept {
  hash_u64(h, static_cast<std::uint64_t>(v));
}

void hash_f32(effect::Sha256& h, float v) noexcept {
  if (v == 0.0F) {
    v = 0.0F;
  }
  std::uint32_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  hash_u32(h, bits);
}

void hash_f64(effect::Sha256& h, double v) noexcept {
  if (v == 0.0) {
    v = 0.0;
  }
  std::uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  hash_u64(h, bits);
}

void hash_str(effect::Sha256& h, std::string_view s) noexcept {
  hash_u64(h, static_cast<std::uint64_t>(s.size()));
  h.update(s);
}

void hash_color_info(effect::Sha256& h, const hal::ColorInfo& c) noexcept {
  hash_u8(h, static_cast<std::uint8_t>(c.primaries));
  hash_u8(h, static_cast<std::uint8_t>(c.transfer));
  hash_u8(h, static_cast<std::uint8_t>(c.matrix));
  hash_u8(h, static_cast<std::uint8_t>(c.range));
  hash_u8(h, static_cast<std::uint8_t>(c.bit_depth));
  hash_u8(h, static_cast<std::uint8_t>(c.alpha));
}

template <typename T>
void hash_anim_value_scalar(effect::Sha256& h, const T& v) noexcept {
  if constexpr (std::is_same_v<T, double>) {
    hash_f64(h, v);
  } else if constexpr (std::is_same_v<T, float>) {
    hash_f32(h, v);
  } else if constexpr (std::is_same_v<T, bool>) {
    hash_bool(h, v);
  } else if constexpr (std::is_same_v<T, std::int64_t>) {
    hash_i64(h, v);
  } else if constexpr (std::is_same_v<T, std::string>) {
    hash_str(h, v);
  } else if constexpr (std::is_same_v<T, core::BigNumber>) {
    hash_bool(h, v.negative);
    hash_str(h, v.digits);
    hash_i64(h, static_cast<std::int64_t>(v.scale));
  } else if constexpr (std::is_same_v<T, core::Vec2>) {
    hash_f64(h, v.x);
    hash_f64(h, v.y);
  } else if constexpr (std::is_same_v<T, core::Vec3>) {
    hash_f64(h, v.x);
    hash_f64(h, v.y);
    hash_f64(h, v.z);
  } else if constexpr (std::is_same_v<T, core::Vec4>) {
    hash_f64(h, v.x);
    hash_f64(h, v.y);
    hash_f64(h, v.z);
    hash_f64(h, v.w);
  } else if constexpr (std::is_same_v<T, core::ColorRGBA>) {
    hash_f32(h, v.r);
    hash_f32(h, v.g);
    hash_f32(h, v.b);
    hash_f32(h, v.a);
  }
}

template <typename T>
void hash_anim_track(effect::Sha256& h, const core::AnimTrack<T>& tr) noexcept {
  hash_anim_value_scalar(h, tr.constant);
  hash_u64(h, static_cast<std::uint64_t>(tr.keyframes.size()));
  for (const auto& kf : tr.keyframes) {
    hash_f64(h, kf.t);
    hash_anim_value_scalar(h, kf.value);
    hash_u8(h, static_cast<std::uint8_t>(kf.easing));
    hash_f32(h, kf.ease[0]);
    hash_f32(h, kf.ease[1]);
    hash_f32(h, kf.ease[2]);
    hash_f32(h, kf.ease[3]);
    hash_f64(h, kf.in_dt);
    hash_f64(h, kf.in_dv);
    hash_f64(h, kf.out_dt);
    hash_f64(h, kf.out_dv);
    hash_u8(h, kf.mode);
  }
}

void hash_anim_value(effect::Sha256& h, const core::AnimValue& av) {
  hash_u64(h, static_cast<std::uint64_t>(av.index()));
  std::visit([&h](const auto& tr) { hash_anim_track(h, tr); }, av);
}

void hash_animated_layer_transform(effect::Sha256& h,
                                   const core::AnimatedLayerTransform& lt) noexcept {
  hash_anim_track(h, lt.scale_x);
  hash_anim_track(h, lt.scale_y);
  hash_anim_track(h, lt.translate_x);
  hash_anim_track(h, lt.translate_y);
  hash_anim_track(h, lt.rotation_deg);
  hash_anim_track(h, lt.anchor_x);
  hash_anim_track(h, lt.anchor_y);
  hash_anim_track(h, lt.opacity);
  hash_anim_track(h, lt.crop_left);
  hash_anim_track(h, lt.crop_top);
  hash_anim_track(h, lt.crop_right);
  hash_anim_track(h, lt.crop_bottom);
  hash_bool(h, lt.flip_x);
  hash_bool(h, lt.flip_y);
  hash_u8(h, static_cast<std::uint8_t>(lt.blend_mode));
}

void hash_animated_effect_params(effect::Sha256& h, const core::AnimatedEffectParams& ep) {
  hash_bool(h, ep.bypass);
  hash_u64(h, static_cast<std::uint64_t>(ep.args.size()));
  for (const core::NamedAnimParam& arg : ep.args) {
    hash_str(h, arg.name);
    hash_anim_value(h, arg.value);
  }
}

bool read_u32(const json& obj, const char* key, std::uint32_t& out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) {
    return false;
  }
  const std::int64_t v = it->get<std::int64_t>();
  if (v < 0 || v > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
    return false;
  }
  out = static_cast<std::uint32_t>(v);
  return true;
}

bool read_u64(const json& obj, const char* key, std::uint64_t& out) {
  const auto it = obj.find(key);
  if (it == obj.end() || (!it->is_number_unsigned() && !it->is_number_integer())) {
    return false;
  }
  if (it->is_number_integer()) {
    const std::int64_t v = it->get<std::int64_t>();
    if (v < 0) {
      return false;
    }
    out = static_cast<std::uint64_t>(v);
    return true;
  }
  out = it->get<std::uint64_t>();
  return true;
}

bool read_i64(const json& obj, const char* key, std::int64_t& out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) {
    return false;
  }
  out = it->get<std::int64_t>();
  return true;
}

bool read_bool(const json& obj, const char* key, bool& out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_boolean()) {
    return false;
  }
  out = it->get<bool>();
  return true;
}

bool read_str(const json& obj, const char* key, std::string& out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) {
    return false;
  }
  out = it->get<std::string>();
  return true;
}

bool read_f32(const json& obj, const char* key, float& out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) {
    return false;
  }
  const double v = it->get<double>();
  if (!std::isfinite(v)) {
    return false;
  }
  out = static_cast<float>(v);
  return true;
}

template <typename EnumT>
bool read_enum_u8(const json& obj, const char* key, EnumT& out, std::uint8_t max_val) {
  std::uint32_t raw = 0;
  if (!read_u32(obj, key, raw) || raw > static_cast<std::uint32_t>(max_val)) {
    return false;
  }
  out = static_cast<EnumT>(static_cast<std::uint8_t>(raw));
  return true;
}

}  // namespace

bool ExportCheckpoint::valid() const noexcept {
  if (schema_version != kCurrentSchemaVersion) {
    return false;
  }
  if (output_path.empty() || staging_dir.empty() || draft_fingerprint.empty()) {
    return false;
  }
  if (export_out <= export_in) {
    return false;
  }
  if (!config.video_enabled && !config.audio_enabled) {
    return false;
  }
  if (config.video_enabled) {
    if (config.video_width < 2U || config.video_height < 2U || !config.video_fps.valid()) {
      return false;
    }
  }
  if (segment_paths.size() != segment_frame_counts.size()) {
    return false;
  }
  std::uint64_t sum_frames = 0;
  for (std::size_t i = 0; i < segment_paths.size(); ++i) {
    if (segment_paths[i].empty() || segment_frame_counts[i] == 0U) {
      return false;
    }
    if (segment_frame_counts[i] > std::numeric_limits<std::uint64_t>::max() - sum_frames) {
      return false;
    }
    sum_frames += segment_frame_counts[i];
  }
  if (sum_frames != next_video_frame_index) {
    return false;
  }
  if (total_video_frames > 0U && next_video_frame_index > total_video_frames) {
    return false;
  }
  if (next_audio_sample < 0) {
    return false;
  }
  if (audio_pcm_frames > 0U && audio_pcm_path.empty()) {
    return false;
  }
  return true;
}

std::string ExportCheckpoint::to_json() const {
  json cfg;
  cfg["container_format"] = config.container_format;
  cfg["fast_start"] = config.fast_start;
  cfg["video_enabled"] = config.video_enabled;
  cfg["video_codec"] = static_cast<std::uint8_t>(config.video_codec);
  cfg["video_profile"] = static_cast<std::uint8_t>(config.video_profile);
  cfg["video_width"] = config.video_width;
  cfg["video_height"] = config.video_height;
  cfg["video_fps_num"] = config.video_fps.num;
  cfg["video_fps_den"] = config.video_fps.den;
  cfg["video_color_primaries"] = static_cast<std::uint8_t>(config.video_color.primaries);
  cfg["video_color_transfer"] = static_cast<std::uint8_t>(config.video_color.transfer);
  cfg["video_color_matrix"] = static_cast<std::uint8_t>(config.video_color.matrix);
  cfg["video_color_range"] = static_cast<std::uint8_t>(config.video_color.range);
  cfg["video_color_bit_depth"] = static_cast<std::uint8_t>(config.video_color.bit_depth);
  cfg["video_color_alpha"] = static_cast<std::uint8_t>(config.video_color.alpha);
  cfg["preserve_alpha"] = config.preserve_alpha;
  cfg["audio_enabled"] = config.audio_enabled;
  cfg["has_audio_stream"] = config.has_audio_stream;
  cfg["audio_codec"] = static_cast<std::uint8_t>(config.audio_codec);
  cfg["audio_sample_rate"] = config.audio_sample_rate;
  cfg["audio_channel_count"] = config.audio_channel_count;
  cfg["audio_channel_layout_channels"] = config.audio_channel_layout.channels;
  cfg["audio_channel_layout_mask"] = config.audio_channel_layout.mask;
  cfg["audio_bitrate_bps"] = config.audio_bitrate_bps;
  if (config.target_lufs.has_value() && std::isfinite(*config.target_lufs)) {
    cfg["target_lufs"] = static_cast<double>(*config.target_lufs);
  } else {
    cfg["target_lufs"] = nullptr;
  }
  cfg["true_peak_limit_dbtp"] = static_cast<double>(config.true_peak_limit_dbtp);
  cfg["audio_source_sample_rate"] = config.audio_source_sample_rate;
  cfg["audio_source_channels"] = config.audio_source_channels;

  json root;
  root["schema_version"] = schema_version;
  root["output_path"] = output_path;
  root["staging_dir"] = staging_dir;
  root["draft_fingerprint"] = draft_fingerprint;
  root["config"] = std::move(cfg);
  root["next_video_frame_index"] = next_video_frame_index;
  root["total_video_frames"] = total_video_frames;
  root["next_audio_sample"] = next_audio_sample;
  root["audio_pcm_frames"] = audio_pcm_frames;
  if (measured_lufs.has_value()) {
    if (std::isfinite(*measured_lufs)) {
      root["measured_lufs"] = *measured_lufs;
    } else {
      root["measured_lufs"] = "-inf";
    }
  } else {
    root["measured_lufs"] = nullptr;
  }
  root["segment_paths"] = segment_paths;
  root["segment_frame_counts"] = segment_frame_counts;
  root["audio_pcm_path"] = audio_pcm_path;
  root["export_in_ns"] = export_in.count();
  root["export_out_ns"] = export_out.count();
  return root.dump();
}

core::Expected<ExportCheckpoint> ExportCheckpoint::from_json(std::string_view json_text) {
  if (json_text.empty()) {
    return core::ErrorCode::invalid_argument;
  }
  const json root = json::parse(json_text.begin(), json_text.end(), nullptr,
                                /*allow_exceptions=*/false);
  if (root.is_discarded() || !root.is_object()) {
    return core::ErrorCode::invalid_argument;
  }

  ExportCheckpoint cp;
  if (!read_u32(root, "schema_version", cp.schema_version) ||
      cp.schema_version != kCurrentSchemaVersion) {
    return core::ErrorCode::invalid_argument;
  }
  if (!read_str(root, "output_path", cp.output_path) ||
      !read_str(root, "staging_dir", cp.staging_dir) ||
      !read_str(root, "draft_fingerprint", cp.draft_fingerprint) ||
      !read_u64(root, "next_video_frame_index", cp.next_video_frame_index) ||
      !read_u64(root, "total_video_frames", cp.total_video_frames) ||
      !read_i64(root, "next_audio_sample", cp.next_audio_sample) ||
      !read_u64(root, "audio_pcm_frames", cp.audio_pcm_frames) ||
      !read_str(root, "audio_pcm_path", cp.audio_pcm_path)) {
    return core::ErrorCode::invalid_argument;
  }

  std::int64_t in_ns = 0;
  std::int64_t out_ns = 0;
  if (!read_i64(root, "export_in_ns", in_ns) || !read_i64(root, "export_out_ns", out_ns)) {
    return core::ErrorCode::invalid_argument;
  }
  cp.export_in = std::chrono::nanoseconds{in_ns};
  cp.export_out = std::chrono::nanoseconds{out_ns};

  if (const auto ml_it = root.find("measured_lufs"); ml_it != root.end() && !ml_it->is_null()) {
    if (ml_it->is_number()) {
      const double v = ml_it->get<double>();
      if (!std::isfinite(v)) {
        return core::ErrorCode::invalid_argument;
      }
      cp.measured_lufs = v;
    } else if (ml_it->is_string() && ml_it->get<std::string>() == "-inf") {
      cp.measured_lufs = core::kSilenceLufs;
    } else {
      return core::ErrorCode::invalid_argument;
    }
  }

  const auto seg_it = root.find("segment_paths");
  const auto cnt_it = root.find("segment_frame_counts");
  if (seg_it == root.end() || !seg_it->is_array() || cnt_it == root.end() || !cnt_it->is_array() ||
      seg_it->size() != cnt_it->size()) {
    return core::ErrorCode::invalid_argument;
  }
  cp.segment_paths.reserve(seg_it->size());
  cp.segment_frame_counts.reserve(cnt_it->size());
  for (const auto& elem : *seg_it) {
    if (!elem.is_string()) {
      return core::ErrorCode::invalid_argument;
    }
    cp.segment_paths.push_back(elem.get<std::string>());
  }
  for (const auto& elem : *cnt_it) {
    if (!elem.is_number_unsigned() && !elem.is_number_integer()) {
      return core::ErrorCode::invalid_argument;
    }
    if (elem.is_number_integer() && elem.get<std::int64_t>() < 0) {
      return core::ErrorCode::invalid_argument;
    }
    cp.segment_frame_counts.push_back(elem.get<std::uint64_t>());
  }

  const auto cfg_it = root.find("config");
  if (cfg_it == root.end() || !cfg_it->is_object()) {
    return core::ErrorCode::invalid_argument;
  }
  const json& cfg = *cfg_it;
  if (!read_str(cfg, "container_format", cp.config.container_format) ||
      !read_bool(cfg, "fast_start", cp.config.fast_start) ||
      !read_bool(cfg, "video_enabled", cp.config.video_enabled) ||
      !read_enum_u8(cfg, "video_codec", cp.config.video_codec,
                    static_cast<std::uint8_t>(hal::VideoCodec::prores)) ||
      !read_enum_u8(cfg, "video_profile", cp.config.video_profile,
                    static_cast<std::uint8_t>(hal::VideoProfile::prores_4444_xq)) ||
      !read_u32(cfg, "video_width", cp.config.video_width) ||
      !read_u32(cfg, "video_height", cp.config.video_height) ||
      !read_u32(cfg, "video_fps_num", cp.config.video_fps.num) ||
      !read_u32(cfg, "video_fps_den", cp.config.video_fps.den) ||
      !read_enum_u8(cfg, "video_color_primaries", cp.config.video_color.primaries,
                    static_cast<std::uint8_t>(hal::ColorPrimaries::dji_d_gamut)) ||
      !read_enum_u8(cfg, "video_color_transfer", cp.config.video_color.transfer,
                    static_cast<std::uint8_t>(hal::TransferFunction::d_log)) ||
      !read_enum_u8(cfg, "video_color_matrix", cp.config.video_color.matrix,
                    static_cast<std::uint8_t>(hal::MatrixCoefficients::unspecified)) ||
      !read_enum_u8(cfg, "video_color_range", cp.config.video_color.range,
                    static_cast<std::uint8_t>(hal::ColorRange::full)) ||
      !read_enum_u8(cfg, "video_color_bit_depth", cp.config.video_color.bit_depth,
                    static_cast<std::uint8_t>(hal::BitDepth::float16)) ||
      !read_enum_u8(cfg, "video_color_alpha", cp.config.video_color.alpha,
                    static_cast<std::uint8_t>(hal::AlphaMode::premultiplied)) ||
      !read_bool(cfg, "preserve_alpha", cp.config.preserve_alpha) ||
      !read_bool(cfg, "audio_enabled", cp.config.audio_enabled) ||
      !read_bool(cfg, "has_audio_stream", cp.config.has_audio_stream) ||
      !read_enum_u8(cfg, "audio_codec", cp.config.audio_codec,
                    static_cast<std::uint8_t>(hal::AudioCodec::pcm_f32le)) ||
      !read_u32(cfg, "audio_sample_rate", cp.config.audio_sample_rate) ||
      !read_u32(cfg, "audio_channel_count", cp.config.audio_channel_count) ||
      !read_u32(cfg, "audio_channel_layout_channels", cp.config.audio_channel_layout.channels) ||
      !read_u64(cfg, "audio_channel_layout_mask", cp.config.audio_channel_layout.mask) ||
      !read_u32(cfg, "audio_bitrate_bps", cp.config.audio_bitrate_bps) ||
      !read_f32(cfg, "true_peak_limit_dbtp", cp.config.true_peak_limit_dbtp) ||
      !read_u32(cfg, "audio_source_sample_rate", cp.config.audio_source_sample_rate) ||
      !read_u32(cfg, "audio_source_channels", cp.config.audio_source_channels)) {
    return core::ErrorCode::invalid_argument;
  }

  if (const auto tl_it = cfg.find("target_lufs"); tl_it != cfg.end() && !tl_it->is_null()) {
    if (!tl_it->is_number()) {
      return core::ErrorCode::invalid_argument;
    }
    const double v = tl_it->get<double>();
    if (!std::isfinite(v)) {
      return core::ErrorCode::invalid_argument;
    }
    cp.config.target_lufs = static_cast<float>(v);
  }

  if (!cp.valid()) {
    return core::ErrorCode::invalid_argument;
  }
  return cp;
}

namespace detail {

std::string compute_export_fingerprint(const EditorContent& content, const ExportConfig& config,
                                       std::chrono::nanoseconds export_in,
                                       std::chrono::nanoseconds export_out,
                                       const core::EffectParams* effect_params,
                                       core::RationalFps resolved_fps, std::uint32_t target_w,
                                       std::uint32_t target_h, bool has_audio_stream) {
  effect::Sha256 h;
  hash_str(h, "yacut-export-checkpoint-v1");

  // 1. Export range & canvas.
  hash_i64(h, export_in.count());
  hash_i64(h, export_out.count());
  hash_u32(h, content.canvas_width);
  hash_u32(h, content.canvas_height);
  hash_i64(h, content.duration.count());

  // 2. ExportConfig (container, video, audio, subtitle).
  hash_str(h, config.container.format);
  hash_bool(h, config.container.fast_start);
  hash_u64(h, static_cast<std::uint64_t>(config.container.metadata.size()));
  for (const auto& [k, v] : config.container.metadata) {
    hash_str(h, k);
    hash_str(h, v);
  }

  hash_bool(h, config.video.enabled);
  hash_u8(h, static_cast<std::uint8_t>(config.video.codec));
  hash_u8(h, static_cast<std::uint8_t>(config.video.profile));
  hash_u8(h, static_cast<std::uint8_t>(config.video.speed_preset));
  hash_u32(h, target_w);
  hash_u32(h, target_h);
  hash_u8(h, static_cast<std::uint8_t>(config.video.fill_mode));
  hash_u32(h, resolved_fps.num);
  hash_u32(h, resolved_fps.den);
  hash_u8(h, static_cast<std::uint8_t>(config.video.rate_control.mode));
  hash_u8(h, static_cast<std::uint8_t>(config.video.rate_control.quality_preset));
  hash_f32(h, config.video.rate_control.quality);
  hash_u64(h, config.video.rate_control.target_bitrate_bps);
  hash_u64(h, config.video.rate_control.max_bitrate_bps);
  hash_i64(h, config.video.keyframe_interval.count());
  hash_i64(h, static_cast<std::int64_t>(config.video.max_b_frames));
  hash_bool(h, config.video.closed_gop);
  hash_color_info(h, config.video.color);
  hash_bool(h, config.video.hdr_metadata.has_value());
  if (config.video.hdr_metadata.has_value()) {
    hash_f32(h, config.video.hdr_metadata->max_content_light_level);
    hash_f32(h, config.video.hdr_metadata->max_frame_average_light_level);
    hash_f32(h, config.video.hdr_metadata->mastering_max_luminance);
    hash_f32(h, config.video.hdr_metadata->mastering_min_luminance);
  }
  hash_bool(h, config.video.preserve_alpha);

  hash_bool(h, config.audio.enabled);
  hash_bool(h, has_audio_stream);
  hash_u8(h, static_cast<std::uint8_t>(config.audio.codec));
  hash_u32(h, config.audio.sample_rate);
  hash_u32(h, config.audio.channel_count);
  hash_u32(h, config.audio.channel_layout.channels);
  hash_u64(h, config.audio.channel_layout.mask);
  hash_u32(h, config.audio.bitrate_bps);
  hash_bool(h, config.audio.target_lufs.has_value());
  if (config.audio.target_lufs.has_value()) {
    hash_f32(h, *config.audio.target_lufs);
  }
  hash_f32(h, config.audio.true_peak_limit_dbtp);

  hash_u8(h, static_cast<std::uint8_t>(config.subtitle.mode));
  hash_u8(h, static_cast<std::uint8_t>(config.subtitle.soft_codec));
  hash_u8(h, static_cast<std::uint8_t>(config.subtitle.sidecar_format));
  hash_u64(h, static_cast<std::uint64_t>(config.subtitle.track_ids.size()));
  for (const std::string& tid : config.subtitle.track_ids) {
    hash_str(h, tid);
  }

  // 3. Sorted Assets & Track Kinds (deterministic across unordered_map layouts).
  std::map<core::AssetId, std::string_view> sorted_assets;
  for (const auto& [aid, entry] : content.assets) {
    sorted_assets.emplace(aid, entry.path);
  }
  hash_u64(h, static_cast<std::uint64_t>(sorted_assets.size()));
  for (const auto& [aid, path] : sorted_assets) {
    hash_u64(h, aid);
    hash_str(h, path);
  }

  std::map<core::TrackId, TrackKind> sorted_track_kinds(content.track_kinds.begin(),
                                                        content.track_kinds.end());
  hash_u64(h, static_cast<std::uint64_t>(sorted_track_kinds.size()));
  for (const auto& [tid, kind] : sorted_track_kinds) {
    hash_u64(h, tid);
    hash_u8(h, static_cast<std::uint8_t>(kind));
    if (effect_params != nullptr) {
      if (const auto* ta = effect_params->find_track_audio(tid); ta != nullptr) {
        hash_u8(h, 1U);
        hash_bool(h, ta->mute);
        hash_anim_track(h, ta->volume);
      } else {
        hash_u8(h, 0U);
      }
    }
  }

  // 4. Timeline Clips + per-clip L1 params + clip effects.
  const auto& clips = content.timeline.clips();
  hash_u64(h, static_cast<std::uint64_t>(clips.size()));
  for (const core::Clip& c : clips) {
    hash_u64(h, c.id);
    hash_u64(h, c.track);
    hash_u64(h, c.asset_id);
    hash_u32(h, c.layer);
    hash_i64(h, c.timeline_start.count());
    hash_i64(h, c.source_in.count());
    hash_i64(h, c.source_out.count());
    hash_f64(h, c.speed);
    hash_bool(h, c.preserve_pitch);
    hash_bool(h, c.reversed);
    hash_f32(h, c.volume);
    hash_i64(h, c.fade_in.count());
    hash_i64(h, c.fade_out.count());
    hash_bool(h, c.offline);
    hash_bool(h, c.is_image);
    hash_bool(h, c.is_text);
    hash_u8(h, static_cast<std::uint8_t>(c.overflow_policy));

    if (effect_params != nullptr) {
      if (const auto* lt = effect_params->find_animated(c.track, c.id); lt != nullptr) {
        hash_u8(h, 1U);
        hash_animated_layer_transform(h, *lt);
      } else {
        hash_u8(h, 0U);
      }
      if (const auto* ca = effect_params->find_clip_audio(c.track, c.id); ca != nullptr) {
        hash_u8(h, 1U);
        hash_bool(h, ca->mute);
        hash_i64(h, ca->fade_in_ms);
        hash_i64(h, ca->fade_out_ms);
        hash_anim_track(h, ca->volume);
      } else {
        hash_u8(h, 0U);
      }
    }

    if (const auto fx_it = content.clip_effects.find(c.id); fx_it != content.clip_effects.end()) {
      hash_u64(h, static_cast<std::uint64_t>(fx_it->second.size()));
      for (const core::ClipEffectSpec& fx : fx_it->second) {
        hash_u64(h, fx.instance_id);
        hash_str(h, fx.kind);
        hash_f64(h, fx.intensity);
        hash_u64(h, fx.package_asset_id);
        if (effect_params != nullptr) {
          if (const auto* ep = effect_params->find_effect(fx.instance_id); ep != nullptr) {
            hash_u8(h, 1U);
            hash_animated_effect_params(h, *ep);
          } else {
            hash_u8(h, 0U);
          }
        }
      }
    } else {
      hash_u64(h, 0U);
    }
  }

  // 5. Track modifiers (transitions).
  std::map<core::TrackId, const core::TrackModifierSpec*> sorted_mods;
  for (const auto& [tid, mod] : content.track_modifiers) {
    sorted_mods.emplace(tid, &mod);
  }
  hash_u64(h, static_cast<std::uint64_t>(sorted_mods.size()));
  for (const auto& [tid, mod] : sorted_mods) {
    hash_u64(h, tid);
    hash_u64(h, static_cast<std::uint64_t>(mod->transitions.size()));
    for (const core::TransitionBindingSpec& tr : mod->transitions) {
      hash_u64(h, tr.instance_id);
      hash_u64(h, tr.from_clip);
      hash_u64(h, tr.to_clip);
      hash_str(h, tr.mode);
      hash_u64(h, tr.package_asset_id);
      if (effect_params != nullptr) {
        if (const auto* ep = effect_params->find_effect(tr.instance_id); ep != nullptr) {
          hash_u8(h, 1U);
          hash_animated_effect_params(h, *ep);
        } else {
          hash_u8(h, 0U);
        }
      }
    }
  }

  // 6. Subtitle tracks.
  hash_u64(h, static_cast<std::uint64_t>(content.subtitle_tracks.size()));
  for (const SubtitleTrackEntry& st : content.subtitle_tracks) {
    hash_str(h, st.id);
    hash_str(h, st.language);
    hash_str(h, st.asset_path);
    hash_u64(h, static_cast<std::uint64_t>(st.clips.size()));
    for (const SubtitleClipEntry& sc : st.clips) {
      hash_str(h, sc.id);
      hash_i64(h, sc.timeline_start_ms);
      hash_i64(h, sc.timeline_end_ms);
      hash_str(h, sc.text);
      hash_str(h, sc.font_family);
      hash_f64(h, sc.font_size);
      hash_bool(h, sc.bold);
      hash_bool(h, sc.italic);
      hash_bool(h, sc.underline);
      hash_str(h, sc.color);
      hash_str(h, sc.stroke_color);
      hash_f64(h, sc.stroke_width);
    }
  }

  // 7. Text clips (if any).
  if (content.text_snapshot != nullptr) {
    std::map<core::ClipId, const TextClipRuntimeData*> sorted_text;
    for (const auto& [cid, data] : content.text_snapshot->text_clips) {
      sorted_text.emplace(cid, &data);
    }
    hash_u64(h, static_cast<std::uint64_t>(sorted_text.size()));
    for (const auto& [cid, data] : sorted_text) {
      hash_u64(h, cid);
      hash_i64(h, data->timeline_start.count());
      hash_i64(h, data->timeline_end.count());
      hash_str(h, data->style.text);
      hash_str(h, data->style.font_family);
      hash_str(h, data->style.color);
    }
  } else {
    hash_u64(h, 0U);
  }

  return h.finalize_hex();
}

std::string make_resume_staging_dir(const std::string& output_path) {
  const std::filesystem::path out = core::utf8_to_path(output_path);
  const std::string fname = core::path_to_utf8(out.filename());
  const std::string dir_name = "." + (fname.empty() ? std::string("export") : fname) +
                               ".yacut_resume";
  const std::filesystem::path dir =
      out.has_parent_path() ? (out.parent_path() / core::utf8_to_path(dir_name))
                            : core::utf8_to_path(dir_name);
  return core::path_to_utf8(dir);
}

void discard_checkpoint_files(const ExportCheckpoint& checkpoint) noexcept {
  try {
    std::error_code ec;
    const std::filesystem::path out_path =
        checkpoint.output_path.empty() ? std::filesystem::path{}
                                       : core::utf8_to_path(checkpoint.output_path);

    auto safe_remove_file = [&](const std::string& utf8_path) {
      if (utf8_path.empty()) {
        return;
      }
      const std::filesystem::path p = core::utf8_to_path(utf8_path);
      if (!out_path.empty() && p == out_path) {
        return;
      }
      std::error_code local_ec;
      std::filesystem::remove(p, local_ec);
    };

    for (const std::string& seg : checkpoint.segment_paths) {
      safe_remove_file(seg);
    }
    safe_remove_file(checkpoint.audio_pcm_path);

    if (!checkpoint.staging_dir.empty()) {
      const std::filesystem::path dir = core::utf8_to_path(checkpoint.staging_dir);
      // 防误删根目录或目标文件本身。
      if (dir.has_filename() && dir != dir.root_path() &&
          (out_path.empty() || dir != out_path)) {
        std::filesystem::remove_all(dir, ec);
      }
    }
  } catch (...) {
    return;
  }
}

}  // namespace detail
}  // namespace yacut::editor
