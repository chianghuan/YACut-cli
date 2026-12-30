// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "cli_internal.hpp"
#include "inspect_visual_helpers.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yacut/editor/bgra_utils.hpp"
#include "yacut/editor/grab_common.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/media_grabber.hpp"

namespace yacut::cli {
namespace {

core::Status encode_bgra_frame_to_file(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
    const editor::GrabbedFrame& frame, std::string_view output_path,
    hal::ImageEncodeFormat format) {
  const hal::ImageInput input = editor::detail::make_image_input(frame);
  const hal::ImageEncodeOptions enc_opts =
      editor::detail::make_image_encode_options(format, 90, 85, false);
  return editor::detail::encode_image_to_file(encoders, input, output_path, enc_opts);
}

core::Status save_custom_contact_sheet(
    const std::vector<std::unique_ptr<hal::IImageEncoder>>& encoders,
    const std::vector<std::chrono::nanoseconds>& timestamps,
    const std::vector<editor::GrabbedFrame>& frames, std::uint32_t cols, std::uint32_t rows,
    hal::ImageEncodeFormat format, std::string_view output_path) {
  if (frames.empty() || frames.size() != timestamps.size()) {
    return core::ErrorCode::invalid_argument;
  }
  editor::detail::ContactSheetSpec spec{};
  spec.columns = cols;
  spec.rows = rows;
  spec.format = format;

  auto canvas_exp = editor::detail::ContactSheetCanvas::create(
      spec, frames.front().width, frames.front().height, frames.size());
  if (!canvas_exp) {
    return canvas_exp.error();
  }
  editor::detail::ContactSheetCanvas& canvas = canvas_exp.value();
  const editor::GrabSize cell = canvas.cell_size();

  for (std::size_t i = 0; i < frames.size(); ++i) {
    editor::GrabbedFrame cell_frame;
    cell_frame.width = cell.width;
    cell_frame.height = cell.height;
    cell_frame.stride = cell.width * 4U;
    cell_frame.format = hal::PixelFormat::bgra8;
    cell_frame.pixels.resize(static_cast<std::size_t>(cell_frame.stride) * cell_frame.height, 0U);
    editor::detail::resample_bgra_frame(frames[i].pixels.data(), frames[i].width, frames[i].height,
                                        cell_frame.pixels.data(), cell_frame.width,
                                        cell_frame.height, core::FillMode::aspect_fit);
    std::vector<editor::detail::GrabRequestSlot> slot{{i, timestamps[i]}};
    canvas.blit_cells(slot, cell_frame, timestamps[i], spec.draw_timecode);
  }
  return canvas.save(encoders, output_path, spec);
}

}  // namespace

ExitCode cmd_inspect_video(CliContext& ctx, const std::vector<std::string>& args) {
  const bool json_any = ctx.effective_json(args);
  bool json_mode = ctx.default_json();
  std::string raw_input_path;
  std::string raw_output_path;
  std::string raw_resource_root;
  std::optional<std::vector<std::int64_t>> at_list_ms;
  std::optional<RangeSpec> range_spec;
  std::optional<OnionSpec> onion_spec;
  bool keyframes = false;
  bool show_bounds = false;
  std::optional<NormalizedCrop> crop_rect;
  std::optional<std::pair<std::uint32_t, std::uint32_t>> contact_grid;
  std::optional<hal::ImageEncodeFormat> explicit_format;

  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--help" || arg == "-h") {
      ctx.write_stdout(
          "Usage: yacut inspect-video <file|draft.json> -o <out_path_or_dir>\n"
          "  [--at <ms[,ms,...]>] [--range <start:end:step>] [--keyframes]\n"
          "  [--onion <start:end:count>] [--contact-sheet <cols>x<rows>]\n"
          "  [--show-bounds] [--crop <x,y,w,h>] [--format png|jpg|webp]\n"
          "  [--resource-root <dir>] [--json]\n");
      return ExitCode::ok;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < args.size()) {
      raw_output_path = args[++i];
    } else if (arg == "--at" && i + 1 < args.size()) {
      at_list_ms = parse_timestamp_list(args[++i]);
      if (!at_list_ms.has_value()) {
        return ctx.emit_error(
            json_any, "inspect-video", "invalid_argument",
            "invalid --at value (expected non-negative ms or comma-separated ms list)",
            ExitCode::usage_error);
      }
    } else if (arg == "--range" && i + 1 < args.size()) {
      range_spec = parse_range(args[++i]);
      if (!range_spec.has_value()) {
        return ctx.emit_error(json_any, "inspect-video", "invalid_argument",
                              "invalid --range value (expected start:end:step in ms)",
                              ExitCode::usage_error);
      }
    } else if (arg == "--onion" && i + 1 < args.size()) {
      onion_spec = parse_onion_spec(args[++i]);
      if (!onion_spec.has_value()) {
        return ctx.emit_error(
            json_any, "inspect-video", "invalid_argument",
            "invalid --onion value (expected start_ms:end_ms:count with 2 <= count <= 32)",
            ExitCode::usage_error);
      }
    } else if (arg == "--keyframes") {
      keyframes = true;
    } else if (arg == "--show-bounds") {
      show_bounds = true;
    } else if (arg == "--crop" && i + 1 < args.size()) {
      crop_rect = parse_crop_rect(args[++i]);
      if (!crop_rect.has_value()) {
        return ctx.emit_error(
            json_any, "inspect-video", "invalid_argument",
            "invalid --crop value (expected normalized x,y,w,h in [0,1] with x+w<=1, y+h<=1)",
            ExitCode::usage_error);
      }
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

  const int source_mode_count = (at_list_ms.has_value() ? 1 : 0) +
                                (range_spec.has_value() ? 1 : 0) + (keyframes ? 1 : 0) +
                                (onion_spec.has_value() ? 1 : 0);
  if (source_mode_count > 1) {
    return ctx.emit_error(json_mode, "inspect-video", "invalid_argument",
                          "--at, --range, --keyframes, and --onion are mutually exclusive",
                          ExitCode::usage_error);
  }
  if (contact_grid.has_value() && (keyframes || onion_spec.has_value())) {
    return ctx.emit_error(json_mode, "inspect-video", "invalid_argument",
                          "--contact-sheet cannot be combined with --keyframes or --onion",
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
  std::vector<std::chrono::nanoseconds> explicit_timestamps;
  if (at_list_ms.has_value()) {
    explicit_timestamps.reserve(at_list_ms->size());
    for (std::int64_t ms : *at_list_ms) {
      explicit_timestamps.push_back(std::chrono::milliseconds(ms));
    }
  } else if (range_spec.has_value()) {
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
    explicit_timestamps.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t idx = 0; idx < count; ++idx) {
      const std::int64_t t = range_spec->start_ms + static_cast<std::int64_t>(idx * step);
      explicit_timestamps.push_back(std::chrono::milliseconds(t));
    }
  }

  if (ctx.is_cancelled()) {
    return ctx.emit_cancelled(json_mode, "inspect-video");
  }

  const bool is_multi_at_dir =
      !contact_grid.has_value() && at_list_ms.has_value() && at_list_ms->size() > 1U;
  const bool is_range_dir = !contact_grid.has_value() && range_spec.has_value();
  if (is_range_dir || is_multi_at_dir || keyframes) {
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
  const std::string ext = editor::detail::image_format_extension(format);

  std::string mode_name = "single";
  std::vector<std::string> output_files;
  json bounds_json = json::array();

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
    auto encoders = editor::detail::create_image_encoders(&backends);

    if (onion_spec.has_value()) {
      mode_name = "onion";
      const auto onion_ts = build_onion_timestamps(*onion_spec);
      std::vector<editor::GrabbedFrame> grabbed;
      grabbed.reserve(onion_ts.size());
      for (const auto& ts : onion_ts) {
        auto fr = grabber.grab(ts);
        if (!fr) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(fr.error()),
                                std::string("failed to grab onion frame: ") +
                                    std::string(core::error_message(fr.error())),
                                ExitCode::runtime_error);
        }
        grabbed.push_back(std::move(fr.value()));
      }
      editor::GrabbedFrame blended = blend_onion_frames(grabbed);
      if (crop_rect.has_value()) {
        blended = crop_bgra_frame(blended, *crop_rect);
      }
      const core::Status st = encode_bgra_frame_to_file(encoders, blended, output_path, format);
      if (!st.ok()) {
        return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                              std::string("failed to save onion image: ") +
                                  std::string(core::error_message(st.error())),
                              ExitCode::runtime_error);
      }
      output_files.push_back(output_path);
    } else if (contact_grid.has_value()) {
      mode_name = "contact_sheet";
      if (!crop_rect.has_value()) {
        editor::MediaContactSheetOptions cs{};
        cs.timestamps = explicit_timestamps;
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
      } else {
        auto sample_ts = editor::detail::resolve_contact_sheet_timestamps(
            explicit_timestamps, std::chrono::nanoseconds::zero(), std::chrono::nanoseconds::zero(),
            grabber.duration(), contact_grid->first, contact_grid->second);
        if (!sample_ts) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(sample_ts.error()),
                                "failed to resolve contact sheet timestamps",
                                ExitCode::runtime_error);
        }
        std::vector<editor::GrabbedFrame> frames;
        frames.reserve(sample_ts.value().size());
        for (const auto& ts : sample_ts.value()) {
          auto fr = grabber.grab(ts);
          if (!fr) {
            return ctx.emit_error(json_mode, "inspect-video", error_code_slug(fr.error()),
                                  "failed to grab contact sheet frame", ExitCode::runtime_error);
          }
          frames.push_back(crop_bgra_frame(fr.value(), *crop_rect));
        }
        const core::Status st =
            save_custom_contact_sheet(encoders, sample_ts.value(), frames, contact_grid->first,
                                      contact_grid->second, format, output_path);
        if (!st.ok()) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                                "failed to save cropped contact sheet", ExitCode::runtime_error);
        }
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
    } else if (is_range_dir || is_multi_at_dir) {
      mode_name = is_range_dir ? "range" : "multi";
      if (!crop_rect.has_value()) {
        editor::MediaGrabSaveOptions save_opts{};
        save_opts.format = format;
        auto batch = grabber.save_batch(explicit_timestamps, output_path, "frame_", save_opts);
        if (!batch) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(batch.error()),
                                std::string("failed to save frame batch: ") +
                                    std::string(core::error_message(batch.error())),
                                ExitCode::runtime_error);
        }
        output_files = std::move(batch.value());
      } else {
        for (std::size_t idx = 0; idx < explicit_timestamps.size(); ++idx) {
          auto fr = grabber.grab(explicit_timestamps[idx]);
          if (!fr) {
            return ctx.emit_error(json_mode, "inspect-video", error_code_slug(fr.error()),
                                  "failed to grab frame", ExitCode::runtime_error);
          }
          const editor::GrabbedFrame cropped = crop_bgra_frame(fr.value(), *crop_rect);
          const std::string out_file =
              editor::detail::format_batch_image_path(output_path, "frame_", idx, ext);
          const core::Status st = encode_bgra_frame_to_file(encoders, cropped, out_file, format);
          if (!st.ok()) {
            return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                                  "failed to save cropped frame", ExitCode::runtime_error);
          }
          output_files.push_back(out_file);
        }
      }
    } else {
      mode_name = "single";
      const std::chrono::milliseconds pts(
          !explicit_timestamps.empty()
              ? std::chrono::duration_cast<std::chrono::milliseconds>(explicit_timestamps.front())
                    .count()
              : 0);
      if (!crop_rect.has_value()) {
        editor::MediaGrabSaveOptions save_opts{};
        save_opts.format = format;
        const core::Status st = grabber.save(pts, output_path, save_opts);
        if (!st.ok()) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                                std::string("failed to save frame: ") +
                                    std::string(core::error_message(st.error())),
                                ExitCode::runtime_error);
        }
      } else {
        auto fr = grabber.grab(pts);
        if (!fr) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(fr.error()),
                                "failed to grab frame", ExitCode::runtime_error);
        }
        const editor::GrabbedFrame cropped = crop_bgra_frame(fr.value(), *crop_rect);
        const core::Status st = encode_bgra_frame_to_file(encoders, cropped, output_path, format);
        if (!st.ok()) {
          return ctx.emit_error(json_mode, "inspect-video", error_code_slug(st.error()),
                                "failed to save cropped frame", ExitCode::runtime_error);
        }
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

    core::BackendRegistry enc_backends;
    register_platform_backends(enc_backends);
    auto encoders = editor::detail::create_image_encoders(&enc_backends);
    editor::YACutGrabber& grabber = ed.grabber();
    core::Status op_status{};

    auto grab_and_postprocess = [&](std::chrono::nanoseconds ts,
                                    bool record_bounds) -> core::Expected<editor::GrabbedFrame> {
      auto fr = grabber.grab(ts);
      if (!fr) {
        return fr.error();
      }
      editor::GrabbedFrame out = std::move(fr.value());
      if (show_bounds) {
        const auto layers = ed.query_layer_bounds(ts);
        draw_bounds_overlay_bgra(out, layers);
        if (record_bounds) {
          const std::int64_t ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(ts).count();
          bounds_json.push_back(serialize_frame_bounds(ms, layers));
        }
      }
      if (crop_rect.has_value()) {
        out = crop_bgra_frame(out, *crop_rect);
      }
      return out;
    };

    if (onion_spec.has_value()) {
      mode_name = "onion";
      const auto onion_ts = build_onion_timestamps(*onion_spec);
      std::vector<editor::GrabbedFrame> grabbed;
      grabbed.reserve(onion_ts.size());
      for (const auto& ts : onion_ts) {
        auto fr = grabber.grab(ts);
        if (!fr) {
          op_status = fr.error();
          break;
        }
        grabbed.push_back(std::move(fr.value()));
      }
      if (op_status.ok()) {
        editor::GrabbedFrame blended = blend_onion_frames(grabbed);
        if (show_bounds && !onion_ts.empty()) {
          const auto last_ts = onion_ts.back();
          const auto layers = ed.query_layer_bounds(last_ts);
          draw_bounds_overlay_bgra(blended, layers);
          const std::int64_t ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(last_ts).count();
          bounds_json.push_back(serialize_frame_bounds(ms, layers));
        }
        if (crop_rect.has_value()) {
          blended = crop_bgra_frame(blended, *crop_rect);
        }
        op_status = encode_bgra_frame_to_file(encoders, blended, output_path, format);
        if (op_status.ok()) {
          output_files.push_back(output_path);
        }
      }
    } else if (contact_grid.has_value()) {
      mode_name = "contact_sheet";
      if (!show_bounds && !crop_rect.has_value()) {
        editor::ContactSheetOptions cs{};
        cs.timestamps = explicit_timestamps;
        cs.columns = contact_grid->first;
        cs.rows = contact_grid->second;
        cs.format = format;
        op_status = grabber.save_contact_sheet(output_path, cs);
        if (op_status.ok()) {
          output_files.push_back(output_path);
        }
      } else {
        auto sample_ts = editor::detail::resolve_contact_sheet_timestamps(
            explicit_timestamps, std::chrono::nanoseconds::zero(), std::chrono::nanoseconds::zero(),
            ed.duration(), contact_grid->first, contact_grid->second);
        if (!sample_ts) {
          op_status = sample_ts.error();
        } else {
          std::vector<editor::GrabbedFrame> frames;
          frames.reserve(sample_ts.value().size());
          for (const auto& ts : sample_ts.value()) {
            auto fr = grab_and_postprocess(ts, /*record_bounds=*/true);
            if (!fr) {
              op_status = fr.error();
              break;
            }
            frames.push_back(std::move(fr.value()));
          }
          if (op_status.ok()) {
            op_status =
                save_custom_contact_sheet(encoders, sample_ts.value(), frames, contact_grid->first,
                                          contact_grid->second, format, output_path);
            if (op_status.ok()) {
              output_files.push_back(output_path);
            }
          }
        }
      }
    } else if (is_range_dir || is_multi_at_dir) {
      mode_name = is_range_dir ? "range" : "multi";
      if (!show_bounds && !crop_rect.has_value()) {
        editor::GrabSaveOptions save_opts{};
        save_opts.format = format;
        auto batch = grabber.save_batch(explicit_timestamps, output_path, "frame_", save_opts);
        if (batch) {
          output_files = std::move(batch.value());
        } else {
          op_status = batch.error();
        }
      } else {
        for (std::size_t idx = 0; idx < explicit_timestamps.size(); ++idx) {
          auto fr = grab_and_postprocess(explicit_timestamps[idx], /*record_bounds=*/true);
          if (!fr) {
            op_status = fr.error();
            break;
          }
          const std::string out_file =
              editor::detail::format_batch_image_path(output_path, "frame_", idx, ext);
          op_status = encode_bgra_frame_to_file(encoders, fr.value(), out_file, format);
          if (!op_status.ok()) {
            break;
          }
          output_files.push_back(out_file);
        }
      }
    } else {
      mode_name = "single";
      const std::chrono::nanoseconds pts =
          !explicit_timestamps.empty() ? explicit_timestamps.front() : std::chrono::nanoseconds{0};
      if (!show_bounds && !crop_rect.has_value()) {
        editor::GrabSaveOptions save_opts{};
        save_opts.format = format;
        op_status = grabber.save(pts, output_path, save_opts);
        if (op_status.ok()) {
          output_files.push_back(output_path);
        }
      } else {
        auto fr = grab_and_postprocess(pts, /*record_bounds=*/true);
        if (!fr) {
          op_status = fr.error();
        } else {
          op_status = encode_bgra_frame_to_file(encoders, fr.value(), output_path, format);
          if (op_status.ok()) {
            output_files.push_back(output_path);
          }
        }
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
    json data = {
        {"input", input_path},
        {"mode", mode_name},
        {"output", output_path},
        {"count", output_files.size()},
        {"files", output_files},
    };
    if (show_bounds) {
      data["bounds"] = std::move(bounds_json);
    }
    ctx.emit_json_ok("inspect-video", data);
  } else {
    std::ostringstream out;
    out << "Saved " << output_files.size() << " image(s) (" << mode_name << ") -> " << output_path
        << "\n";
    ctx.write_stdout(out.str());
  }
  return ExitCode::ok;
}

}  // namespace yacut::cli
