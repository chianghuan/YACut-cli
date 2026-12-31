// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/core/color_analysis.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/hal/image_decoder.hpp"

namespace yacut::cli {
namespace {

constexpr std::uint32_t kAnalysisMaxDim = 640U;

struct GrabbedMediaResult {
  std::vector<editor::GrabbedFrame> frames;
  std::int64_t duration_ms = 0;
};

void compute_analysis_size(std::uint32_t src_w, std::uint32_t src_h, std::uint32_t& out_w,
                           std::uint32_t& out_h) noexcept {
  if (src_w == 0U || src_h == 0U) {
    out_w = 0U;
    out_h = 0U;
    return;
  }
  const std::uint32_t max_side = std::max(src_w, src_h);
  if (max_side <= kAnalysisMaxDim) {
    out_w = src_w;
    out_h = src_h;
    return;
  }
  const double scale = static_cast<double>(kAnalysisMaxDim) / static_cast<double>(max_side);
  out_w = std::max<std::uint32_t>(2U, static_cast<std::uint32_t>(std::lround(src_w * scale)));
  out_h = std::max<std::uint32_t>(2U, static_cast<std::uint32_t>(std::lround(src_h * scale)));
}

std::optional<editor::GrabbedFrame> try_decode_still_image(const core::BackendRegistry& backends,
                                                           std::string_view path) {
  hal::ImageDecodeOptions opts{};
  opts.max_width = kAnalysisMaxDim;
  opts.max_height = kAnalysisMaxDim;

  for (const auto& info : backends.available(core::BackendKind::image_decoder)) {
    auto created = backends.create(core::BackendKind::image_decoder, info.name);
    if (!created || !created.value()) {
      continue;
    }
    auto* dec = dynamic_cast<hal::IImageDecoder*>(created.value().get());
    if (dec == nullptr) {
      continue;
    }
    auto decoded = dec->decode_file(path, opts);
    if (!decoded || !decoded.value().frame.valid() || decoded.value().width == 0U ||
        decoded.value().height == 0U) {
      continue;
    }
    const hal::DecodedImage& img = decoded.value();
    const std::size_t expected_bytes =
        static_cast<std::size_t>(img.stride) * static_cast<std::size_t>(img.height);
    if (img.frame.payload() == nullptr || img.frame.size() < expected_bytes) {
      continue;
    }
    editor::GrabbedFrame frame{};
    frame.width = img.width;
    frame.height = img.height;
    frame.stride = img.stride;
    frame.format = img.format;
    frame.expect_pts = std::chrono::nanoseconds{0};
    frame.actual_pts = std::chrono::nanoseconds{0};
    frame.pixels.resize(expected_bytes);
    std::memcpy(frame.pixels.data(), img.frame.payload(), expected_bytes);
    return frame;
  }
  return std::nullopt;
}

core::Expected<GrabbedMediaResult> sample_media_frames(CliContext& ctx, std::string_view path,
                                                       std::optional<std::int64_t> at_ms,
                                                       std::uint32_t sample_count,
                                                       bool full_span_for_keyframes,
                                                       std::string& out_err_msg) {
  core::BackendRegistry backends;
  register_platform_backends(backends);

  const auto probe_res = editor::probe_media(path);
  const bool is_image = probe_res.has_value() && probe_res.value().kind == editor::MediaKind::image;

  if (is_image) {
    if (auto img_frame = try_decode_still_image(backends, path); img_frame.has_value()) {
      GrabbedMediaResult res{};
      res.duration_ms = 0;
      res.frames.push_back(std::move(*img_frame));
      return res;
    }
  }

  editor::MediaGrabberConfig grab_cfg{};
  grab_cfg.backends = &backends;
  grab_cfg.prefer_gpu = false;
  auto opened = editor::MediaGrabber::open(path, grab_cfg);
  if (!opened) {
    out_err_msg = std::string("failed to open media: ") +
                  std::string(core::error_message(opened.error()));
    return opened.error();
  }
  editor::MediaGrabber& grabber = *opened.value();
  const std::int64_t dur_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(grabber.duration()).count();

  editor::MediaGrabOptions grab_opts{};
  compute_analysis_size(grabber.width(), grabber.height(), grab_opts.width, grab_opts.height);
  grab_opts.tolerance = editor::GrabTolerance::exact();

  std::vector<std::int64_t> target_ms;
  if (at_ms.has_value()) {
    const std::int64_t clamped =
        (dur_ms > 0) ? std::clamp<std::int64_t>(*at_ms, 0, dur_ms) : std::max<std::int64_t>(*at_ms, 0);
    target_ms.push_back(clamped);
  } else if (is_image || dur_ms <= 0 || sample_count <= 1U) {
    target_ms.push_back(dur_ms > 0 ? dur_ms / 2 : 0);
  } else {
    const std::uint32_t n = sample_count;
    target_ms.reserve(n);
    const double start_ms = full_span_for_keyframes ? 0.0 : (static_cast<double>(dur_ms) * 0.05);
    const double end_ms =
        full_span_for_keyframes ? static_cast<double>(std::max<std::int64_t>(dur_ms - 1, 0))
                                : (static_cast<double>(dur_ms) * 0.95);
    for (std::uint32_t i = 0; i < n; ++i) {
      const double frac = (n > 1U) ? (static_cast<double>(i) / static_cast<double>(n - 1U)) : 0.0;
      const auto ts = static_cast<std::int64_t>(std::llround(start_ms + frac * (end_ms - start_ms)));
      if (target_ms.empty() || ts > target_ms.back()) {
        target_ms.push_back(ts);
      }
    }
  }

  GrabbedMediaResult res{};
  res.duration_ms = std::max<std::int64_t>(dur_ms, 0);
  res.frames.reserve(target_ms.size());

  for (std::int64_t ms : target_ms) {
    if (ctx.is_cancelled()) {
      out_err_msg = "operation cancelled";
      return core::ErrorCode::cancelled;
    }
    auto fr = grabber.grab(std::chrono::milliseconds(ms), grab_opts);
    if (!fr) {
      // Tolerate tail seek failures if we already grabbed valid frames.
      if (!res.frames.empty()) {
        continue;
      }
      out_err_msg = std::string("failed to decode frame at ") + std::to_string(ms) + " ms: " +
                    std::string(core::error_message(fr.error()));
      return fr.error();
    }
    fr.value().expect_pts = std::chrono::milliseconds(ms);
    res.frames.push_back(std::move(fr.value()));
  }

  if (res.frames.empty()) {
    out_err_msg = "no decodable video frames found in media";
    return core::ErrorCode::decode_failed;
  }
  return res;
}

std::vector<core::ColorFrameView> make_frame_views(const std::vector<editor::GrabbedFrame>& frames) {
  std::vector<core::ColorFrameView> views;
  views.reserve(frames.size());
  for (const auto& f : frames) {
    core::ColorFrameView v{};
    v.bgra = f.pixels.data();
    v.width = f.width;
    v.height = f.height;
    v.stride = f.stride;
    v.timestamp_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(f.expect_pts).count();
    views.push_back(v);
  }
  return views;
}

double round4(float v) noexcept {
  return std::round(static_cast<double>(v) * 10000.0) / 10000.0;
}

json serialize_vec3(const std::array<float, 3>& v) {
  return json::array({round4(v[0]), round4(v[1]), round4(v[2])});
}

json serialize_suggested_levels(const core::SuggestedLevels& lvl) {
  return {
      {"in_black", round4(lvl.in_black)},
      {"in_white", round4(lvl.in_white)},
      {"gamma", round4(lvl.gamma)},
      {"out_black", round4(lvl.out_black)},
      {"out_white", round4(lvl.out_white)},
      {"wb_gain", serialize_vec3(lvl.wb_gain)},
  };
}

json serialize_scalar_kfs(const std::vector<core::ScalarKeyframe>& kfs) {
  json arr = json::array();
  for (const auto& kf : kfs) {
    arr.push_back({{"t", kf.t}, {"v", round4(kf.v)}});
  }
  return arr;
}

json serialize_vec3_kfs(const std::vector<core::Vec3Keyframe>& kfs) {
  json arr = json::array();
  for (const auto& kf : kfs) {
    arr.push_back({{"t", kf.t}, {"v", serialize_vec3(kf.v)}});
  }
  return arr;
}

void print_color_usage(CliContext& ctx) {
  ctx.write_stdout(
      "Usage:\n"
      "  yacut color analyze <media> [--samples <N>] [--at <ms>] [--chroma-key]\n"
      "      [--keyframes] [--cut-threshold <float>] [--json]\n"
      "  yacut color match <src_media> --ref <ref_media_or_image> -o <out.cube>\n"
      "      [--size <17|33>] [--strength <0..1>] [--src-at <ms>] [--ref-at <ms>]\n"
      "      [--samples <N>] [--json]\n");
}

ExitCode cmd_color_analyze(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_media_path;
  std::optional<std::uint32_t> explicit_samples;
  std::optional<std::int64_t> at_ms;
  bool do_chroma_key = false;
  bool do_keyframes = false;
  float cut_threshold = 0.35F;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut color analyze <media> [--samples <N>] [--at <ms>] [--chroma-key]\n"
          "  [--keyframes] [--cut-threshold <float>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--samples" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U || *val > 256U) {
        return ctx.emit_error(json_any, "color analyze", "invalid_argument",
                              "invalid --samples value (expected integer in 1..256)",
                              ExitCode::usage_error);
      }
      explicit_samples = *val;
    } else if (arg == "--at" && i + 1 < args.size()) {
      const auto val = parse_integer<std::int64_t>(args[++i]);
      if (!val.has_value() || *val < 0) {
        return ctx.emit_error(json_any, "color analyze", "invalid_argument",
                              "invalid --at value (expected non-negative ms)",
                              ExitCode::usage_error);
      }
      at_ms = *val;
    } else if (arg == "--chroma-key") {
      do_chroma_key = true;
    } else if (arg == "--keyframes") {
      do_keyframes = true;
    } else if (arg == "--cut-threshold" && i + 1 < args.size()) {
      const auto val = parse_float(args[++i]);
      if (!val.has_value() || *val <= 0.0F || *val > 1.0F) {
        return ctx.emit_error(json_any, "color analyze", "invalid_argument",
                              "invalid --cut-threshold value (expected float in (0, 1])",
                              ExitCode::usage_error);
      }
      cut_threshold = *val;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "color analyze", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_media_path.empty()) {
      raw_media_path = arg;
    } else {
      return ctx.emit_error(json_any, "color analyze", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_media_path.empty()) {
    return ctx.emit_error(json_mode, "color analyze", "missing_argument",
                          "missing required <media> argument", ExitCode::usage_error);
  }
  if (at_ms.has_value() && do_keyframes) {
    return ctx.emit_error(json_mode, "color analyze", "invalid_argument",
                          "--at and --keyframes cannot be combined", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_media = ctx.resolve_path(raw_media_path, path_err_code, path_err_msg);
  if (!resolved_media.has_value()) {
    return ctx.emit_error(json_mode, "color analyze", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& media_path = *resolved_media;

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "color analyze");
  }

  const std::uint32_t sample_count =
      explicit_samples.value_or(do_keyframes ? 24U : 12U);
  std::string grab_err;
  auto grabbed = sample_media_frames(ctx, media_path, at_ms, sample_count, do_keyframes, grab_err);
  if (!grabbed) {
    if (grabbed.error() == core::ErrorCode::cancelled) {
      return ctx.emit_cancelled(json_mode, "color analyze");
    }
    return ctx.emit_error(json_mode, "color analyze", error_code_slug(grabbed.error()), grab_err,
                          ExitCode::runtime_error);
  }

  const auto views = make_frame_views(grabbed.value().frames);
  auto exp_res = core::analyze_exposure_and_wb(views);
  if (!exp_res) {
    return ctx.emit_error(json_mode, "color analyze", error_code_slug(exp_res.error()),
                          "exposure/WB analysis failed", ExitCode::runtime_error);
  }
  const core::ExposureAnalysisResult& exp = exp_res.value();

  std::optional<core::LevelsKeyframes> kfs;
  if (do_keyframes) {
    core::KeyframeSmoothingOptions kf_opts{};
    kf_opts.cut_threshold = cut_threshold;
    kfs = core::smooth_levels_keyframes(exp.frames, kf_opts);
  }

  std::optional<core::ChromaKeyAnalysisResult> ck;
  if (do_chroma_key) {
    auto ck_res = core::analyze_chroma_key(views);
    if (!ck_res) {
      return ctx.emit_error(json_mode, "color analyze", error_code_slug(ck_res.error()),
                            "chroma key analysis failed", ExitCode::runtime_error);
    }
    ck = std::move(ck_res.value());
  }

  if (json_mode) {
    json data = {
        {"path", media_path},
        {"samples_analyzed", views.size()},
        {"duration_ms", grabbed.value().duration_ms},
        {"exposure",
         {
             {"log_luma_p005", round4(exp.log_luma_p005)},
             {"log_luma_p50", round4(exp.log_luma_p50)},
             {"log_luma_p995", round4(exp.log_luma_p995)},
             {"linear_luma_p005", round4(exp.linear_luma_p005)},
             {"linear_luma_p50", round4(exp.linear_luma_p50)},
             {"linear_luma_p995", round4(exp.linear_luma_p995)},
         }},
        {"suggested_levels", serialize_suggested_levels(exp.suggested_levels)},
    };
    if (kfs.has_value()) {
      data["keyframes"] = {
          {"cut_threshold", round4(cut_threshold)},
          {"scene_cuts_ms", kfs->scene_cuts_ms},
          {"in_black", serialize_scalar_kfs(kfs->in_black)},
          {"in_white", serialize_scalar_kfs(kfs->in_white)},
          {"gamma", serialize_scalar_kfs(kfs->gamma)},
          {"wb_gain", serialize_vec3_kfs(kfs->wb_gain)},
      };
    }
    if (ck.has_value()) {
      data["suggested_chroma_key"] = {
          {"key_color", serialize_vec3(ck->suggested_chroma_key.key_color)},
          {"similarity", round4(ck->suggested_chroma_key.similarity)},
          {"smoothness", round4(ck->suggested_chroma_key.smoothness)},
          {"despill", round4(ck->suggested_chroma_key.despill)},
      };
      data["chroma_key_analysis"] = {
          {"confidence", round4(ck->confidence)},
          {"bg_chroma_std", round4(ck->bg_chroma_std)},
          {"detected_screen", ck->detected_screen},
      };
    }
    ctx.emit_json_ok("color analyze", data);
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << std::fixed << std::setprecision(4) << "Color Analysis: " << media_path << "\n"
      << "  Samples: " << views.size() << " | Duration: " << grabbed.value().duration_ms << " ms\n"
      << "  ACEScct Luma Percentiles: p0.5%=" << exp.log_luma_p005
      << ", p50%=" << exp.log_luma_p50 << ", p99.5%=" << exp.log_luma_p995 << "\n"
      << "  Suggested Levels (levels.yafx): in_black=" << exp.suggested_levels.in_black
      << ", in_white=" << exp.suggested_levels.in_white
      << ", gamma=" << exp.suggested_levels.gamma
      << ", wb_gain=[" << exp.suggested_levels.wb_gain[0] << ", "
      << exp.suggested_levels.wb_gain[1] << ", " << exp.suggested_levels.wb_gain[2] << "]\n";
  if (kfs.has_value()) {
    out << "  Keyframes (2-pass smoothed): " << kfs->gamma.size()
        << " points, scene_cuts=" << kfs->scene_cuts_ms.size() << "\n";
  }
  if (ck.has_value()) {
    out << "  Suggested Chroma Key (chroma_key.yafx): screen=" << ck->detected_screen
        << ", key_color=[" << ck->suggested_chroma_key.key_color[0] << ", "
        << ck->suggested_chroma_key.key_color[1] << ", " << ck->suggested_chroma_key.key_color[2]
        << "], similarity=" << ck->suggested_chroma_key.similarity
        << ", smoothness=" << ck->suggested_chroma_key.smoothness
        << ", despill=" << ck->suggested_chroma_key.despill
        << " (confidence=" << ck->confidence << ", bg_chroma_std=" << ck->bg_chroma_std << ")\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

ExitCode cmd_color_match(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_src_path;
  std::string raw_ref_path;
  std::string raw_out_path;
  std::uint32_t lut_size = 33U;
  float strength = 1.0F;
  std::optional<std::int64_t> src_at_ms;
  std::optional<std::int64_t> ref_at_ms;
  std::uint32_t samples = 8U;

  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut color match <src_media> --ref <ref_media_or_image> -o <out.cube>\n"
          "  [--size <17|33>] [--strength <0..1>] [--src-at <ms>] [--ref-at <ms>]\n"
          "  [--samples <N>] [--json]\n");
      return ExitCode::ok;
    } else if (arg == "--ref" && i + 1 < args.size()) {
      raw_ref_path = args[++i];
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      raw_out_path = args[++i];
    } else if (arg == "--size" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || (*val != 17U && *val != 33U)) {
        return ctx.emit_error(json_any, "color match", "invalid_argument",
                              "invalid --size value (expected 17 or 33)", ExitCode::usage_error);
      }
      lut_size = *val;
    } else if (arg == "--strength" && i + 1 < args.size()) {
      const auto val = parse_float(args[++i]);
      if (!val.has_value() || *val < 0.0F || *val > 1.0F) {
        return ctx.emit_error(json_any, "color match", "invalid_argument",
                              "invalid --strength value (expected float in [0, 1])",
                              ExitCode::usage_error);
      }
      strength = *val;
    } else if (arg == "--src-at" && i + 1 < args.size()) {
      const auto val = parse_integer<std::int64_t>(args[++i]);
      if (!val.has_value() || *val < 0) {
        return ctx.emit_error(json_any, "color match", "invalid_argument",
                              "invalid --src-at value (expected non-negative ms)",
                              ExitCode::usage_error);
      }
      src_at_ms = *val;
    } else if (arg == "--ref-at" && i + 1 < args.size()) {
      const auto val = parse_integer<std::int64_t>(args[++i]);
      if (!val.has_value() || *val < 0) {
        return ctx.emit_error(json_any, "color match", "invalid_argument",
                              "invalid --ref-at value (expected non-negative ms)",
                              ExitCode::usage_error);
      }
      ref_at_ms = *val;
    } else if (arg == "--samples" && i + 1 < args.size()) {
      const auto val = parse_integer<std::uint32_t>(args[++i]);
      if (!val.has_value() || *val == 0U || *val > 128U) {
        return ctx.emit_error(json_any, "color match", "invalid_argument",
                              "invalid --samples value (expected integer in 1..128)",
                              ExitCode::usage_error);
      }
      samples = *val;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "color match", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_src_path.empty()) {
      raw_src_path = arg;
    } else {
      return ctx.emit_error(json_any, "color match", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_src_path.empty() || raw_ref_path.empty() || raw_out_path.empty()) {
    return ctx.emit_error(json_mode, "color match", "missing_argument",
                          "color match requires <src_media>, --ref <ref_media_or_image>, and -o <out.cube>",
                          ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_src = ctx.resolve_path(raw_src_path, path_err_code, path_err_msg);
  if (!resolved_src.has_value()) {
    return ctx.emit_error(json_mode, "color match", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const auto resolved_ref = ctx.resolve_path(raw_ref_path, path_err_code, path_err_msg);
  if (!resolved_ref.has_value()) {
    return ctx.emit_error(json_mode, "color match", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const auto resolved_out = ctx.resolve_path(raw_out_path, path_err_code, path_err_msg);
  if (!resolved_out.has_value()) {
    return ctx.emit_error(json_mode, "color match", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "color match");
  }

  std::string src_err;
  auto src_grabbed =
      sample_media_frames(ctx, *resolved_src, src_at_ms, samples, false, src_err);
  if (!src_grabbed) {
    if (src_grabbed.error() == core::ErrorCode::cancelled) {
      return ctx.emit_cancelled(json_mode, "color match");
    }
    return ctx.emit_error(json_mode, "color match", error_code_slug(src_grabbed.error()),
                          "source media: " + src_err, ExitCode::runtime_error);
  }

  std::string ref_err;
  auto ref_grabbed =
      sample_media_frames(ctx, *resolved_ref, ref_at_ms, samples, false, ref_err);
  if (!ref_grabbed) {
    if (ref_grabbed.error() == core::ErrorCode::cancelled) {
      return ctx.emit_cancelled(json_mode, "color match");
    }
    return ctx.emit_error(json_mode, "color match", error_code_slug(ref_grabbed.error()),
                          "reference media: " + ref_err, ExitCode::runtime_error);
  }

  const auto src_views = make_frame_views(src_grabbed.value().frames);
  const auto ref_views = make_frame_views(ref_grabbed.value().frames);

  core::ShotMatchOptions match_opts{};
  match_opts.lut_size = lut_size;
  match_opts.strength = strength;
  match_opts.title = "YACut Shot Match";

  auto match_res = core::fit_shot_match_cube_lut(src_views, ref_views, match_opts);
  if (!match_res) {
    return ctx.emit_error(json_mode, "color match", error_code_slug(match_res.error()),
                          "failed to fit shot-match 3D LUT", ExitCode::runtime_error);
  }

  // Ensure output parent directory exists before atomic write.
  const std::filesystem::path out_fs = path_from_utf8(*resolved_out);
  if (out_fs.has_parent_path()) {
    std::error_code dir_ec;
    std::filesystem::create_directories(out_fs.parent_path(), dir_ec);
    if (dir_ec) {
      return ctx.emit_error(json_mode, "color match", "io_error",
                            "failed to create output directory for: " + *resolved_out,
                            ExitCode::runtime_error);
    }
  }

  const core::Status write_st = core::write_cube_lut_file(*resolved_out, match_res.value().cube_text);
  if (!write_st.ok()) {
    return ctx.emit_error(json_mode, "color match", error_code_slug(write_st.error()),
                          "failed to write .cube LUT file: " + *resolved_out,
                          ExitCode::runtime_error);
  }

  const core::ShotMatchResult& mr = match_res.value();
  if (json_mode) {
    ctx.emit_json_ok(
        "color match",
        {
            {"source", *resolved_src},
            {"reference", *resolved_ref},
            {"output", *resolved_out},
            {"lut_size", mr.lut_size},
            {"strength", round4(mr.strength)},
            {"src_samples", src_views.size()},
            {"ref_samples", ref_views.size()},
            {"src_oklab",
             {{"mean", serialize_vec3(mr.src_stats.mean)},
              {"stddev", serialize_vec3(mr.src_stats.stddev)}}},
            {"ref_oklab",
             {{"mean", serialize_vec3(mr.ref_stats.mean)},
              {"stddev", serialize_vec3(mr.ref_stats.stddev)}}},
        });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << std::fixed << std::setprecision(4) << "Color Match LUT written: " << *resolved_out << "\n"
      << "  Source:    " << *resolved_src << " (" << src_views.size() << " samples)\n"
      << "  Reference: " << *resolved_ref << " (" << ref_views.size() << " samples)\n"
      << "  LUT Size:  " << mr.lut_size << "^3 | Strength: " << mr.strength << "\n"
      << "  Oklab Mean: src=[" << mr.src_stats.mean[0] << ", " << mr.src_stats.mean[1] << ", "
      << mr.src_stats.mean[2] << "] -> ref=[" << mr.ref_stats.mean[0] << ", "
      << mr.ref_stats.mean[1] << ", " << mr.ref_stats.mean[2] << "]\n";
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

}  // namespace

ExitCode cmd_color(CliContext& ctx, const std::vector<std::string>& args) {
  if (args.size() < 2U) {
    print_color_usage(ctx);
    return ExitCode::usage_error;
  }
  const std::string& sub = args[1];
  if (sub == "--help" || sub == "-h" || sub == "help") {
    print_color_usage(ctx);
    return ExitCode::ok;
  }
  if (sub == "analyze") {
    return cmd_color_analyze(ctx, args);
  }
  if (sub == "match") {
    return cmd_color_match(ctx, args);
  }
  return ctx.emit_error(ctx.effective_json(args), "color", "unknown_subcommand",
                        "unknown color subcommand: " + sub + " (expected analyze or match)",
                        ExitCode::usage_error);
}

}  // namespace yacut::cli
