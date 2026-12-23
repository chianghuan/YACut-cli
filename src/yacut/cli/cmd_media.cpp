// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_extract.hpp"
#include "yacut/editor/media_grabber.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"

namespace yacut::cli {
namespace {

json serialize_audio_stream(const editor::AudioStreamProbe& a) {
  const std::int64_t duration_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(a.duration).count();
  return {
      {"stream_index", a.stream_index},
      {"codec", a.codec_name},
      {"sample_rate", a.sample_rate},
      {"channels", a.channel_count},
      {"layout", a.channel_layout.name()},
      {"language", a.language},
      {"title", a.title},
      {"is_default", a.is_default},
      {"bitrate_bps", a.bitrate_bps},
      {"duration_ms", duration_ms},
  };
}

}  // namespace

// ---- Subcommand: probe -----------------------------------------------------

ExitCode cmd_probe(CliContext& ctx, const std::vector<std::string>& args) {
  bool json_mode = ctx.default_json();
  std::string raw_file_path;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout("Usage: yacut probe <file> [--json]\n");
      return ExitCode::ok;
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(ctx.effective_json(args), "probe", "invalid_argument",
                            "unknown option: " + arg, ExitCode::usage_error);
    } else if (raw_file_path.empty()) {
      raw_file_path = arg;
    } else {
      return ctx.emit_error(ctx.effective_json(args), "probe", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }
  if (raw_file_path.empty()) {
    return ctx.emit_error(json_mode, "probe", "missing_argument",
                          "missing required <file> argument", ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_file = ctx.resolve_path(raw_file_path, path_err_code, path_err_msg);
  if (!resolved_file.has_value()) {
    return ctx.emit_error(json_mode, "probe", path_err_code, path_err_msg, ExitCode::usage_error);
  }
  const std::string& file_path = *resolved_file;

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "probe");
  }

  const core::Expected<editor::MediaProbe> result = editor::probe_media(file_path);
  if (!result) {
    return ctx.emit_error(json_mode, "probe", error_code_slug(result.error()),
                          std::string("failed to probe media: ") +
                              std::string(core::error_message(result.error())),
                          ExitCode::runtime_error);
  }

  const editor::MediaProbe& p = result.value();
  const std::int64_t duration_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(p.duration).count();

  if (json_mode) {
    json video_json = nullptr;
    if (p.video.has_value()) {
      const auto& v = *p.video;
      const double fps_val =
          v.fps.den > 0 ? static_cast<double>(v.fps.num) / static_cast<double>(v.fps.den) : 0.0;
      json hdr_json = nullptr;
      if (v.hdr_metadata.has_value()) {
        hdr_json = {
            {"max_cll", v.hdr_metadata->max_content_light_level},
            {"max_fall", v.hdr_metadata->max_frame_average_light_level},
            {"mastering_max_luminance", v.hdr_metadata->mastering_max_luminance},
            {"mastering_min_luminance", v.hdr_metadata->mastering_min_luminance},
        };
      }
      json dv_json = nullptr;
      json dv_profile = nullptr;
      if (v.dolby_vision.has_value()) {
        dv_profile = v.dolby_vision->profile;
        dv_json = {
            {"profile", v.dolby_vision->profile},
            {"level", v.dolby_vision->level},
            {"bl_signal_compatibility_id", v.dolby_vision->bl_signal_compatibility_id},
            {"rpu_present", v.dolby_vision->rpu_present},
            {"el_present", v.dolby_vision->el_present},
            {"bl_present", v.dolby_vision->bl_present},
        };
      }
      video_json = {
          {"stream_index", v.stream_index},
          {"width", v.width},
          {"height", v.height},
          {"display_width", v.display_width},
          {"display_height", v.display_height},
          {"rotation_cw", v.rotation_cw},
          {"flip_horizontal", v.flip_horizontal},
          {"sar_num", v.sar_num},
          {"sar_den", v.sar_den},
          {"fps_num", v.fps.num},
          {"fps_den", v.fps.den},
          {"fps", fps_val},
          {"codec", v.codec_name},
          {"pixel_format", v.pixel_format},
          {"bitrate_bps", v.bitrate_bps},
          {"has_alpha", v.has_alpha},
          {"color",
           {
               {"primaries", color_primaries_name(v.color.primaries)},
               {"transfer", transfer_name(v.color.transfer)},
               {"matrix", matrix_name(v.color.matrix)},
               {"range", color_range_name(v.color.range)},
               {"bit_depth", static_cast<int>(v.color.bit_depth)},
               {"alpha", alpha_mode_name(v.color.alpha)},
               {"hdr", v.color.hdr()},
           }},
          {"hdr_metadata", std::move(hdr_json)},
          {"dv_profile", std::move(dv_profile)},
          {"dolby_vision", std::move(dv_json)},
      };
    }

    json audio_json = nullptr;
    if (p.audio.has_value()) {
      audio_json = serialize_audio_stream(*p.audio);
    }

    json audio_streams = json::array();
    for (const auto& a : p.audio_streams) {
      audio_streams.push_back(serialize_audio_stream(a));
    }

    json subtitles = json::array();
    for (const auto& s : p.subtitle_streams) {
      subtitles.push_back({
          {"stream_index", s.stream_index},
          {"codec", s.codec_name},
          {"language", s.language},
          {"title", s.title},
          {"is_default", s.is_default},
      });
    }

    ctx.emit_json_ok("probe", {
                                  {"path", file_path},
                                  {"kind", media_kind_name(p.kind)},
                                  {"container_format", p.container_format},
                                  {"file_size_bytes", p.file_size_bytes},
                                  {"bitrate_bps", p.bitrate_bps},
                                  {"width", p.width},
                                  {"height", p.height},
                                  {"duration_ms", duration_ms},
                                  {"video", std::move(video_json)},
                                  {"audio", std::move(audio_json)},
                                  {"audio_streams", std::move(audio_streams)},
                                  {"subtitles", std::move(subtitles)},
                              });
    return ExitCode::ok;
  }

  std::ostringstream out;
  out << "File: " << file_path << "\n"
      << "Kind: " << media_kind_name(p.kind) << " | Format: " << p.container_format
      << " | Duration: " << duration_ms << " ms | Size: " << p.file_size_bytes << " bytes\n";
  if (p.video.has_value()) {
    const auto& v = *p.video;
    out << "Video: " << v.codec_name << " " << v.width << "x" << v.height << " (display "
        << v.display_width << "x" << v.display_height << ", rot " << v.rotation_cw << ") "
        << v.fps.num << "/" << v.fps.den << " fps " << color_primaries_name(v.color.primaries)
        << "/" << transfer_name(v.color.transfer) << "\n";
  }
  for (const auto& a : p.audio_streams) {
    out << "Audio #" << static_cast<int>(a.stream_index) << ": " << a.codec_name << " "
        << a.sample_rate << " Hz, " << a.channel_count << " ch (" << a.channel_layout.name()
        << ")\n";
  }
  for (const auto& s : p.subtitle_streams) {
    out << "Subtitle #" << static_cast<int>(s.stream_index) << ": " << s.codec_name;
    if (!s.language.empty()) {
      out << " [" << s.language << "]";
    }
    out << "\n";
  }
  ctx.write_stdout(out.str());
  return ExitCode::ok;
}

// ---- Subcommand: inspect-video ---------------------------------------------

ExitCode cmd_inspect_video(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_input_path;
  std::string raw_output_path;
  std::string raw_resource_root;
  std::optional<std::int64_t> at_ms;
  std::optional<RangeSpec> range_spec;
  bool keyframes = false;
  std::optional<std::pair<std::uint32_t, std::uint32_t>> contact_grid;
  std::optional<hal::ImageEncodeFormat> explicit_format;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut inspect-video <file|draft.json> -o <out_path_or_dir>\n"
          "  [--at <ms>] [--range <start:end:step>] [--keyframes]\n"
          "  [--contact-sheet <cols>x<rows>] [--format png|jpg|webp]\n"
          "  [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      raw_output_path = args[++i];
    } else if (arg == "--at" && i + 1 < args.size()) {
      at_ms = parse_integer<std::int64_t>(args[++i]);
      if (!at_ms.has_value() || *at_ms < 0) {
        return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                              "invalid --at value (expected non-negative milliseconds)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--range" && i + 1 < args.size()) {
      range_spec = parse_range(args[++i]);
      if (!range_spec.has_value()) {
        return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                              "invalid --range value (expected start:end:step in ms)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--keyframes") {
      keyframes = true;
    } else if (arg == "--contact-sheet" && i + 1 < args.size()) {
      contact_grid = parse_grid(args[++i]);
      if (!contact_grid.has_value()) {
        return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                              "invalid --contact-sheet value (expected <cols>x<rows>)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--format" && i + 1 < args.size()) {
      explicit_format = parse_image_format(args[++i]);
      if (!explicit_format.has_value()) {
        return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                              "unsupported --format (expected png|jpg|webp)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_input_path.empty()) {
      raw_input_path = arg;
    } else {
      return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_input_path.empty() || raw_output_path.empty()) {
    return ctx.emit_error(json_mode, "inspect-video", "missing_argument",
                          "inspect-video requires <file|draft.json> and -o <out_path_or_dir>",
                          ExitCode::usage_error);
  }

  const int mode_count = (at_ms.has_value() ? 1 : 0) + (range_spec.has_value() ? 1 : 0) +
                         (keyframes ? 1 : 0) + (contact_grid.has_value() ? 1 : 0);
  if (mode_count > 1) {
    return ctx.emit_error(json_mode, "inspect-video", "invalid_argument",
                          "--at, --range, --keyframes, and --contact-sheet are mutually exclusive",
                          ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_input = ctx.resolve_path(raw_input_path, path_err_code, path_err_msg);
  if (!resolved_input.has_value()) {
    return ctx.emit_error(json_mode, "inspect-video", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const auto resolved_output = ctx.resolve_path(raw_output_path, path_err_code, path_err_msg);
  if (!resolved_output.has_value()) {
    return ctx.emit_error(json_mode, "inspect-video", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& input_path = *resolved_input;
  const std::string& output_path = *resolved_output;

  std::string resource_root;
  if (!raw_resource_root.empty()) {
    const auto resolved_root = ctx.resolve_path(raw_resource_root, path_err_code, path_err_msg);
    if (!resolved_root.has_value()) {
      return ctx.emit_error(json_mode, "inspect-video", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    resource_root = *resolved_root;
  }

  const bool is_draft = is_json_file(input_path);
  if (is_draft && keyframes) {
    return ctx.emit_error(json_mode, "inspect-video", "invalid_argument",
                          "--keyframes is only supported for media files, not draft JSON",
                          ExitCode::usage_error);
  }

  constexpr std::uint64_t kMaxRangeFrames = 100000U;
  constexpr std::int64_t kMaxTimestampMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::nanoseconds::max())
          .count();
  std::vector<std::chrono::nanoseconds> range_timestamps;
  if (range_spec.has_value()) {
    if (range_spec->end_ms > kMaxTimestampMs) {
      return ctx.emit_error(json_mode, "inspect-video", "invalid_argument",
                            "--range timestamp exceeds maximum supported range",
                            ExitCode::usage_error);
    }
    const std::uint64_t span =
        static_cast<std::uint64_t>(range_spec->end_ms - range_spec->start_ms);
    const std::uint64_t step = static_cast<std::uint64_t>(range_spec->step_ms);
    const std::uint64_t count = span / step + 1U;
    if (count > kMaxRangeFrames) {
      return ctx.emit_error(json_mode, "inspect-video", "invalid_argument",
                            "--range exceeds maximum of 100000 frames", ExitCode::usage_error);
    }
    range_timestamps.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t idx = 0; idx < count; ++idx) {
      const std::int64_t t = range_spec->start_ms + static_cast<std::int64_t>(idx * step);
      range_timestamps.push_back(std::chrono::milliseconds(t));
    }
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "inspect-video");
  }

  if (range_spec.has_value() || keyframes) {
    std::error_code dir_ec;
    std::filesystem::create_directories(path_from_utf8(output_path), dir_ec);
    if (dir_ec) {
      return ctx.emit_error(json_mode, "inspect-video", "io_error",
                            "failed to create output directory: " + output_path,
                            ExitCode::runtime_error);
    }
  }

  const hal::ImageEncodeFormat default_fmt =
      contact_grid.has_value() ? hal::ImageEncodeFormat::jpeg : hal::ImageEncodeFormat::png;
  const hal::ImageEncodeFormat format =
      explicit_format.value_or(infer_image_format(output_path, default_fmt));

  std::string mode_name = "single";
  std::vector<std::string> output_files;

  if (!is_draft) {
    core::BackendRegistry backends;
    register_platform_backends(backends);
    editor::MediaGrabberConfig grab_cfg{};
    grab_cfg.backends = &backends;
    auto opened = editor::MediaGrabber::open(input_path, grab_cfg);
    if (!opened) {
      return ctx.emit_error(json_mode, "inspect-video", error_code_slug(opened.error()),
                            std::string("failed to open media: ") +
                                std::string(core::error_message(opened.error())),
                            ExitCode::runtime_error);
    }
    editor::MediaGrabber& grabber = *opened.value();

    if (contact_grid.has_value()) {
      mode_name = "contact_sheet";
      editor::MediaContactSheetOptions cs{};
      cs.columns = contact_grid->first;
      cs.rows = contact_grid->second;
      cs.format = format;
      const core::Status st = grabber.save_contact_sheet(output_path, cs);
      if (!st.ok()) {
        return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                              std::string("failed to save contact sheet: ") +
                                  std::string(core::error_message(st.error())),
                              ExitCode::runtime_error);
      }
      output_files.push_back(output_path);
    } else if (keyframes) {
      mode_name = "keyframes";
      editor::MediaGrabSaveOptions save_opts{};
      save_opts.format = format;
      auto kf = grabber.save_keyframes(output_path, "keyframe_", {}, save_opts);
      if (!kf) {
        return ctx.emit_error(json_mode, "inspect-video", error_code_slug(kf.error()),
                              std::string("failed to extract keyframes: ") +
                                  std::string(core::error_message(kf.error())),
                              ExitCode::runtime_error);
      }
      for (const auto& info : kf.value()) {
        output_files.push_back(info.path);
      }
    } else if (range_spec.has_value()) {
      mode_name = "range";
      editor::MediaGrabSaveOptions save_opts{};
      save_opts.format = format;
      auto batch = grabber.save_batch(range_timestamps, output_path, "frame_", save_opts);
      if (!batch) {
        return ctx.emit_error(json_mode, "inspect-video", error_code_slug(batch.error()),
                              std::string("failed to save frame range: ") +
                                  std::string(core::error_message(batch.error())),
                              ExitCode::runtime_error);
      }
      output_files = std::move(batch.value());
    } else {
      mode_name = "single";
      editor::MediaGrabSaveOptions save_opts{};
      save_opts.format = format;
      const std::chrono::milliseconds pts(at_ms.value_or(0));
      const core::Status st = grabber.save(pts, output_path, save_opts);
      if (!st.ok()) {
        return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                              std::string("failed to save frame: ") +
                                  std::string(core::error_message(st.error())),
                              ExitCode::runtime_error);
      }
      output_files.push_back(output_path);
    }
  } else {
    std::string err_code;
    std::string err_msg;
    auto opened = open_draft_editor(input_path, resource_root, editor::EditorConfig{}, true,
                                    err_code, err_msg);
    if (!opened.has_value()) {
      return ctx.emit_error(json_mode, "inspect-video", err_code, err_msg, ExitCode::runtime_error);
    }
    editor::YACutEditor& ed = *opened->editor;
    const core::Status attach_st = ed.attach_grabber();
    if (!attach_st.ok()) {
      return ctx.emit_error(json_mode, "inspect-video", error_code_slug(attach_st.error()),
                            std::string("failed to attach grabber: ") +
                                std::string(core::error_message(attach_st.error())),
                            ExitCode::runtime_error);
    }

    editor::YACutGrabber& grabber = ed.grabber();
    core::Status op_status{};
    if (contact_grid.has_value()) {
      mode_name = "contact_sheet";
      editor::ContactSheetOptions cs{};
      cs.columns = contact_grid->first;
      cs.rows = contact_grid->second;
      cs.format = format;
      op_status = grabber.save_contact_sheet(output_path, cs);
      if (op_status.ok()) {
        output_files.push_back(output_path);
      }
    } else if (range_spec.has_value()) {
      mode_name = "range";
      editor::GrabSaveOptions save_opts{};
      save_opts.format = format;
      auto batch = grabber.save_batch(range_timestamps, output_path, "frame_", save_opts);
      if (batch) {
        output_files = std::move(batch.value());
      } else {
        op_status = batch.error();
      }
    } else {
      mode_name = "single";
      editor::GrabSaveOptions save_opts{};
      save_opts.format = format;
      const std::chrono::milliseconds pts(at_ms.value_or(0));
      op_status = grabber.save(pts, output_path, save_opts);
      if (op_status.ok()) {
        output_files.push_back(output_path);
      }
    }
    static_cast<void>(ed.detach_target());
    if (!op_status.ok()) {
      return ctx.emit_error(json_mode, "inspect-video", error_code_slug(op_status.error()),
                            std::string("failed to inspect draft video: ") +
                                std::string(core::error_message(op_status.error())),
                            ExitCode::runtime_error);
    }
  }

  if (json_mode) {
    ctx.emit_json_ok("inspect-video", {
                                          {"input", input_path},
                                          {"mode", mode_name},
                                          {"output", output_path},
                                          {"count", output_files.size()},
                                          {"files", output_files},
                                      });
  } else {
    std::ostringstream out;
    out << "Saved " << output_files.size() << " image(s) (" << mode_name << ") -> " << output_path
        << "\n";
    ctx.write_stdout(out.str());
  }
  return ExitCode::ok;
}

// ---- Subcommand: extract-audio ---------------------------------------------

ExitCode cmd_extract_audio(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_input_path;
  std::string raw_output_path;
  std::string preset_name;
  std::string raw_resource_root;
  std::optional<std::uint32_t> sample_rate;
  std::optional<std::uint32_t> channels;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut extract-audio <file|draft.json> -o <out.wav|out.m4a>\n"
          "  [--preset <id>] [--sample-rate <N>] [--channels <N>]\n"
          "  [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      raw_output_path = args[++i];
    } else if (arg == "--preset" && i + 1 < args.size()) {
      preset_name = args[++i];
    } else if (arg == "--sample-rate" && i + 1 < args.size()) {
      sample_rate = parse_integer<std::uint32_t>(args[++i]);
      if (!sample_rate.has_value() || *sample_rate == 0U) {
        return ctx.emit_error(json_any, "extract-audio", "invalid_argument",
                              "invalid --sample-rate value", ExitCode::usage_error);
      }
    } else if (arg == "--channels" && i + 1 < args.size()) {
      channels = parse_integer<std::uint32_t>(args[++i]);
      if (!channels.has_value() || *channels == 0U || *channels > 8U) {
        return ctx.emit_error(json_any, "extract-audio", "invalid_argument",
                              "invalid --channels value (expected 1..8)", ExitCode::usage_error);
      }
    } else if (arg == "--resource-root" && i + 1 < args.size()) {
      raw_resource_root = args[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      return ctx.emit_error(json_any, "extract-audio", "invalid_argument",
                            "unknown or incomplete option: " + arg, ExitCode::usage_error);
    } else if (raw_input_path.empty()) {
      raw_input_path = arg;
    } else {
      return ctx.emit_error(json_any, "extract-audio", "invalid_argument",
                            "unexpected extra argument: " + arg, ExitCode::usage_error);
    }
  }

  if (raw_input_path.empty() || raw_output_path.empty()) {
    return ctx.emit_error(json_mode, "extract-audio", "missing_argument",
                          "extract-audio requires <file|draft.json> and -o <out.wav|out.m4a>",
                          ExitCode::usage_error);
  }

  std::string path_err_code;
  std::string path_err_msg;
  const auto resolved_input = ctx.resolve_path(raw_input_path, path_err_code, path_err_msg);
  if (!resolved_input.has_value()) {
    return ctx.emit_error(json_mode, "extract-audio", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const auto resolved_output = ctx.resolve_path(raw_output_path, path_err_code, path_err_msg);
  if (!resolved_output.has_value()) {
    return ctx.emit_error(json_mode, "extract-audio", path_err_code, path_err_msg,
                          ExitCode::usage_error);
  }
  const std::string& input_path = *resolved_input;
  const std::string& output_path = *resolved_output;

  std::string resource_root;
  if (!raw_resource_root.empty()) {
    const auto resolved_root = ctx.resolve_path(raw_resource_root, path_err_code, path_err_msg);
    if (!resolved_root.has_value()) {
      return ctx.emit_error(json_mode, "extract-audio", path_err_code, path_err_msg,
                            ExitCode::usage_error);
    }
    resource_root = *resolved_root;
  }

  std::optional<editor::ExportPreset> parsed_preset;
  if (!preset_name.empty()) {
    parsed_preset = editor::parse_export_preset(preset_name);
    if (!parsed_preset.has_value()) {
      return ctx.emit_error(json_mode, "extract-audio", "invalid_preset",
                            "unknown export preset: " + preset_name, ExitCode::usage_error);
    }
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "extract-audio");
  }

  const std::string ext = file_extension_lower(output_path);
  const bool want_m4a =
      parsed_preset.has_value()
          ? (*parsed_preset == editor::ExportPreset::audio_podcast_m4a)
          : (ext == ".m4a");

  std::uint32_t effective_sr = want_m4a ? 48000U : 16000U;
  std::uint32_t effective_ch = want_m4a ? 2U : 1U;
  std::string format_label = want_m4a ? "m4a" : "wav";

  if (!is_json_file(input_path)) {
    editor::ExtractAudioOptions opts{};
    if (parsed_preset.has_value()) {
      const editor::ExportConfig pcfg = editor::make_export_config(*parsed_preset, output_path);
      opts.sample_rate = pcfg.audio.sample_rate;
      opts.channel_count = pcfg.audio.channel_count;
      opts.bitrate_bps = pcfg.audio.bitrate_bps;
      if (pcfg.container.format == "m4a" || pcfg.audio.codec == editor::AudioExportCodec::aac_lc) {
        opts.format = editor::AudioExtractFormat::m4a_aac;
        format_label = "m4a";
      } else if (pcfg.audio.codec == editor::AudioExportCodec::pcm_f32le) {
        opts.format = editor::AudioExtractFormat::wav_pcm_f32le;
        format_label = "wav";
      } else {
        opts.format = editor::AudioExtractFormat::wav_pcm_s16le;
        format_label = "wav";
      }
    } else if (want_m4a) {
      opts.format = editor::AudioExtractFormat::m4a_aac;
      opts.sample_rate = 48000U;
      opts.channel_count = 2U;
      opts.bitrate_bps = 192000U;
    } else {
      opts.format = editor::AudioExtractFormat::wav_pcm_s16le;
      opts.sample_rate = 16000U;
      opts.channel_count = 1U;
    }

    if (sample_rate.has_value()) {
      opts.sample_rate = *sample_rate;
    }
    if (channels.has_value()) {
      opts.channel_count = *channels;
    }
    effective_sr = opts.sample_rate;
    effective_ch = opts.channel_count;

    core::BackendRegistry backends;
    register_platform_backends(backends);
    opts.backends = &backends;

    const core::Status st = editor::extract_audio(input_path, output_path, opts);
    if (!st.ok()) {
      return ctx.emit_error(json_mode, "extract-audio", error_code_slug(st.error()),
                            std::string("failed to extract audio: ") +
                                std::string(core::error_message(st.error())),
                            ExitCode::runtime_error);
    }
  } else {
    editor::ExportConfig cfg{};
    if (parsed_preset.has_value()) {
      cfg = editor::make_export_config(*parsed_preset, output_path);
    } else if (want_m4a) {
      cfg = editor::make_export_config(editor::ExportPreset::audio_podcast_m4a, output_path);
    } else {
      cfg = editor::make_export_config(editor::ExportPreset::audio_asr_16k_wav, output_path);
    }
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    if (sample_rate.has_value()) {
      cfg.audio.sample_rate = *sample_rate;
    }
    if (channels.has_value()) {
      cfg.audio.channel_count = *channels;
    }
    effective_sr = cfg.audio.sample_rate;
    effective_ch = cfg.audio.channel_count;
    format_label = cfg.container.format;

    std::string err_code;
    std::string err_msg;
    auto opened = open_draft_editor(input_path, resource_root, editor::EditorConfig{}, true,
                                    err_code, err_msg);
    if (!opened.has_value()) {
      return ctx.emit_error(json_mode, "extract-audio", err_code, err_msg, ExitCode::runtime_error);
    }
    editor::YACutEditor& ed = *opened->editor;
    core::Status st = ed.attach_exporter(cfg);
    if (!st.ok()) {
      return ctx.emit_error(json_mode, "extract-audio", error_code_slug(st.error()),
                            std::string("failed to attach exporter: ") +
                                std::string(core::error_message(st.error())),
                            ExitCode::runtime_error);
    }
    {
      std::mutex wait_mu;
      std::condition_variable wait_cv;
      bool cancel_notified = false;
      {
        ScopedCancelHook cancel_hook(ctx.cancel_source(), [&]() {
          {
            std::lock_guard<std::mutex> lock(wait_mu);
            cancel_notified = true;
          }
          wait_cv.notify_all();
        });
        if (ctx.is_cancelled()) {
          st = core::ErrorCode::cancelled;
        } else {
          st = ed.exporter().start();
          if (st.ok()) {
            while (ed.exporter().running()) {
              bool should_cancel = false;
              {
                std::unique_lock<std::mutex> lock(wait_mu);
                wait_cv.wait_for(lock, std::chrono::milliseconds(10),
                                 [&]() { return cancel_notified || ctx.is_cancelled(); });
                should_cancel = cancel_notified || ctx.is_cancelled();
              }
              if (should_cancel) {
                st = ed.exporter().cancel();
                break;
              }
            }
            if (ed.exporter().running() || st.ok()) {
              const core::Status wait_st = ed.exporter().wait();
              if (st.ok()) {
                st = wait_st;
              }
            }
          }
        }
      }
    }
    static_cast<void>(ed.detach_target());
    if (!st.ok()) {
      if (st.error() == core::ErrorCode::cancelled || ctx.is_cancelled()) {
        return ctx.emit_cancelled(json_mode, "extract-audio");
      }
      return ctx.emit_error(json_mode, "extract-audio", error_code_slug(st.error()),
                            std::string("failed to export draft audio: ") +
                                std::string(core::error_message(st.error())),
                            ExitCode::runtime_error);
    }
  }

  std::error_code size_ec;
  const std::uint64_t bytes_written =
      std::filesystem::file_size(path_from_utf8(output_path), size_ec);

  if (json_mode) {
    ctx.emit_json_ok("extract-audio", {
                                          {"input", input_path},
                                          {"output_path", output_path},
                                          {"format", format_label},
                                          {"sample_rate", effective_sr},
                                          {"channels", effective_ch},
                                          {"bytes_written", size_ec ? 0ULL : bytes_written},
                                      });
  } else {
    std::ostringstream out;
    out << "Extracted audio (" << format_label << ", " << effective_sr << " Hz, " << effective_ch
        << " ch, " << (size_ec ? 0ULL : bytes_written) << " bytes) -> " << output_path << "\n";
    ctx.write_stdout(out.str());
  }
  return ExitCode::ok;
}

}  // namespace yacut::cli
