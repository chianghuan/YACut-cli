// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "napi_common.hpp"

#include <cstring>

#include "yacut/core/version.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/sdk.hpp"

namespace yacut::ohos_napi {

namespace {

yacut::editor::WorkingPrecision to_cpp_precision(std::int32_t p) noexcept {
  switch (p) {
    case 1:
      return yacut::editor::WorkingPrecision::bit8;
    case 2:
      return yacut::editor::WorkingPrecision::float16;
    case 0:
    default:
      return yacut::editor::WorkingPrecision::auto_detect;
  }
}

yacut::editor::WorkingColorSpace to_cpp_color_space(std::int32_t cs) noexcept {
  switch (cs) {
    case 1:
      return yacut::editor::WorkingColorSpace::display_p3;
    case 2:
      return yacut::editor::WorkingColorSpace::bt2020_hdr;
    case 3:
      return yacut::editor::WorkingColorSpace::aces_cg;
    case 0:
    default:
      return yacut::editor::WorkingColorSpace::bt709_sdr;
  }
}

yacut::hal::ImageEncodeFormat to_cpp_image_format(std::int32_t fmt) noexcept {
  switch (fmt) {
    case 1:
      return yacut::hal::ImageEncodeFormat::jpeg;
    case 2:
      return yacut::hal::ImageEncodeFormat::bmp;
    case 3:
      return yacut::hal::ImageEncodeFormat::webp;
    case 0:
    default:
      return yacut::hal::ImageEncodeFormat::png;
  }
}

std::int32_t to_runtime_event_kind(yacut::editor::RuntimeEventKind kind) noexcept {
  switch (kind) {
    case yacut::editor::RuntimeEventKind::surface_lost:
      return 0;
    case yacut::editor::RuntimeEventKind::device_lost:
      return 1;
    case yacut::editor::RuntimeEventKind::audio_fallback_silent:
      return 2;
    case yacut::editor::RuntimeEventKind::audio_recovered:
      return 3;
    case yacut::editor::RuntimeEventKind::export_suspended:
      return 4;
  }
  return 0;
}

std::vector<napi_value> get_args(napi_env env, napi_callback_info info, std::size_t max_args) {
  std::size_t argc = max_args;
  std::vector<napi_value> argv(max_args, nullptr);
  napi_get_cb_info(env, info, &argc, argv.data(), nullptr, nullptr);
  argv.resize(argc);
  return argv;
}

napi_value arg_at(const std::vector<napi_value>& argv, std::size_t idx) {
  return idx < argv.size() ? argv[idx] : nullptr;
}

std::shared_ptr<EditorState> require_editor_state(napi_env env, const std::vector<napi_value>& argv,
                                                  std::size_t idx = 0) {
  const std::int64_t handle = get_int64(env, arg_at(argv, idx), 0);
  auto state = lookup_editor_state(handle);
  if (state == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
  }
  return state;
}

yacut::editor::ExportConfig parse_export_config(napi_env env, napi_value cfg_obj,
                                                const yacut::editor::YACutEditor& editor) {
  const std::string output_path = get_prop_string(env, cfg_obj, "outputPath");
  const std::string preset_name = get_prop_string(env, cfg_obj, "presetName");
  const std::string container_fmt = get_prop_string(env, cfg_obj, "containerFormat");
  const std::int32_t fps_num = get_prop_int32(env, cfg_obj, "fpsNum", 0);
  const std::int32_t fps_den = get_prop_int32(env, cfg_obj, "fpsDen", 0);
  const std::int32_t width = get_prop_int32(env, cfg_obj, "width", 0);
  const std::int32_t height = get_prop_int32(env, cfg_obj, "height", 0);
  const std::int64_t bitrate_bps = get_prop_int64(env, cfg_obj, "bitrateBps", 0);
  const double in_ms = get_prop_double(env, cfg_obj, "inMs", 0.0);
  const double out_ms = get_prop_double(env, cfg_obj, "outMs", 0.0);
  const bool video_enabled = get_prop_bool(env, cfg_obj, "videoEnabled", true);
  const bool audio_enabled = get_prop_bool(env, cfg_obj, "audioEnabled", true);
  const bool prefer_hardware = get_prop_bool(env, cfg_obj, "preferHardware", true);
  const bool fast_start = get_prop_bool(env, cfg_obj, "fastStart", true);

  yacut::editor::ExportConfig out{};
  if (!preset_name.empty()) {
    if (const auto preset = yacut::editor::parse_export_preset(preset_name); preset.has_value()) {
      out = yacut::editor::make_export_config(*preset, output_path);
    } else {
      out.output_path = output_path;
    }
  } else {
    out.output_path = output_path;
  }

  if (!container_fmt.empty()) {
    out.container.format = container_fmt;
  }
  out.container.fast_start = fast_start;
  if (width > 0) {
    out.video.width = static_cast<std::uint32_t>(width);
  }
  if (height > 0) {
    out.video.height = static_cast<std::uint32_t>(height);
  }
  if (fps_num > 0 && fps_den > 0) {
    out.video.fps = yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                             static_cast<std::uint32_t>(fps_den)};
  } else {
    out.video.fps = editor.fps();
  }
  if (bitrate_bps > 0) {
    out.video.rate_control.mode = yacut::hal::VideoRateControlMode::vbr;
    out.video.rate_control.target_bitrate_bps = static_cast<std::uint64_t>(bitrate_bps);
  }
  out.video.enabled = video_enabled;
  out.audio.enabled = audio_enabled;
  if (!prefer_hardware) {
    out.video.preferred_backend = "ffmpeg_soft";
  }
  if (in_ms > 0.0) {
    out.export_in = ms_to_ns(in_ms);
  }
  if (out_ms > 0.0) {
    out.export_out = ms_to_ns(out_ms);
  }
  return out;
}

void dispatch_runtime_event_js(napi_env env, napi_value js_cb, RuntimeEventPayload&& payload) {
  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  set_prop_int32(env, obj, "kind", payload.kind);
  set_prop_int32(env, obj, "errorCode", payload.error_code);
  set_prop_string(env, obj, "message", payload.message);
  napi_value global = nullptr;
  napi_get_global(env, &global);
  napi_value result = nullptr;
  napi_call_function(env, global, js_cb, 1, &obj, &result);
}

void dispatch_player_progress_js(napi_env env, napi_value js_cb, PlaybackSnapshotPayload&& payload) {
  napi_value snap = make_playback_snapshot(env, payload);
  napi_value global = nullptr;
  napi_get_global(env, &global);
  napi_value result = nullptr;
  napi_call_function(env, global, js_cb, 1, &snap, &result);
}

void dispatch_export_progress_js(napi_env env, napi_value js_cb,
                                 yacut::editor::ExportSnapshot&& payload) {
  napi_value snap = make_export_snapshot(env, payload);
  napi_value global = nullptr;
  napi_get_global(env, &global);
  napi_value result = nullptr;
  napi_call_function(env, global, js_cb, 1, &snap, &result);
}

yacut::editor::YACutExporter::ProgressCallback make_export_progress_cb(
    napi_env env, napi_value js_cb, const std::shared_ptr<EditorState>& state) {
  if (state->export_progress_tsfn != nullptr) {
    state->export_progress_tsfn->reset();
    state->export_progress_tsfn.reset();
  }
  if (is_null_or_undefined(env, js_cb)) {
    return {};
  }
  auto tsfn = TsfnCallback<yacut::editor::ExportSnapshot>::create(
      env, js_cb, "YACutExportProgress", &dispatch_export_progress_js);
  if (tsfn == nullptr) {
    return {};
  }
  state->export_progress_tsfn = tsfn;
  std::weak_ptr<EditorState> weak_state = state;
  return [tsfn, weak_state](const yacut::editor::ExportSnapshot& snap) {
    auto locked = weak_state.lock();
    if (locked == nullptr || locked->closed.load(std::memory_order_acquire)) {
      return;
    }
    tsfn->call(snap);
  };
}

// ---- Editor N-API Methods ----

napi_value napi_editor_create(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  napi_value cfg_obj = arg_at(argv, 0);

  yacut::editor::EditorConfig cfg{};
  const std::string root = get_prop_string(env, cfg_obj, "resourceRoot", ".");
  cfg.resource_root = root.empty() ? std::string(".") : root;
  cfg.asset_opener = std::make_shared<LocalFileAssetOpener>();
  const std::int32_t fps_num = std::max<std::int32_t>(1, get_prop_int32(env, cfg_obj, "fpsNum", 30));
  const std::int32_t fps_den = std::max<std::int32_t>(1, get_prop_int32(env, cfg_obj, "fpsDen", 1));
  cfg.fps = yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                     static_cast<std::uint32_t>(fps_den)};
  const bool prefer_gpu = get_prop_bool(env, cfg_obj, "preferGpu", true);
  cfg.prefer_gpu = prefer_gpu;
  cfg.working_precision = to_cpp_precision(get_prop_int32(env, cfg_obj, "workingPrecision", 0));
  cfg.working_color_space =
      to_cpp_color_space(get_prop_int32(env, cfg_obj, "workingColorSpace", 0));
  const std::int32_t decode_limit = get_prop_int32(env, cfg_obj, "decodeSessionSoftLimit", 12);
  if (decode_limit >= 0) {
    cfg.decode_session_soft_limit = static_cast<std::size_t>(decode_limit);
  }
  const bool enable_metrics = get_prop_bool(env, cfg_obj, "enableMetrics", false);

  auto created = yacut::editor::YACutEditor::create(std::move(cfg));
  if (!created) {
    throw_if_error(env, created.error());
    return make_int64(env, 0);
  }

  auto state = std::make_shared<EditorState>();
  state->prefer_gpu = prefer_gpu;
  state->editor = std::shared_ptr<yacut::editor::YACutEditor>(std::move(created.value()));

  static_cast<void>(yacut::register_default_backends(state->editor->backends()));

  if (enable_metrics) {
    state->metrics_sink = std::make_shared<HudMetricsSink>();
    state->metrics = std::make_shared<yacut::core::Metrics>(state->metrics_sink);
    state->editor->set_metrics(state->metrics);
  }

  return make_int64(env, register_editor_state(std::move(state)));
}

napi_value napi_editor_close(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  const std::int64_t handle = get_int64(env, arg_at(argv, 0), 0);
  auto state = unregister_editor_state(handle);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::string surface_id_copy;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->closed.store(true, std::memory_order_release);
    surface_id_copy = std::move(state->bound_surface_id);
    if (state->editor != nullptr) {
      state->editor->set_runtime_event_callback({});
      state->editor->player().set_progress_callback({});
      state->editor->exporter().set_progress_callback({});
      static_cast<void>(state->editor->release_resources());
      state->editor.reset();
    }
    if (state->runtime_event_tsfn != nullptr) {
      state->runtime_event_tsfn->reset();
      state->runtime_event_tsfn.reset();
    }
    if (state->player_progress_tsfn != nullptr) {
      state->player_progress_tsfn->reset();
      state->player_progress_tsfn.reset();
    }
    if (state->export_progress_tsfn != nullptr) {
      state->export_progress_tsfn->reset();
      state->export_progress_tsfn.reset();
    }
    if (state->surface != nullptr) {
      state->surface->clear_native_window();
      state->surface.reset();
    }
    state->audio_output.reset();
    if (state->metrics_sink != nullptr) {
      state->metrics_sink->clear();
    }
  }
  if (!surface_id_copy.empty()) {
    xcomponent_unbind_editor(surface_id_copy, state.get());
  }
  return make_undefined(env);
}

napi_value napi_editor_load(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string json = get_string(env, arg_at(argv, 1));
  if (json.empty()) {
    throw_yacut_error(env, SdkErrorCode::kInvalidArgument, "Draft JSON is empty");
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  if (throw_if_error(env, state->editor->load(json))) {
    return make_undefined(env);
  }
  return make_string_array(env, state->editor->warnings());
}

napi_value napi_editor_update_params(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string patch = get_string(env, arg_at(argv, 1));
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, state->editor->update_params(patch));
  return make_undefined(env);
}

napi_value napi_editor_register_effect_package(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string pkg_id = get_string(env, arg_at(argv, 1));
  const std::string local_path = get_string(env, arg_at(argv, 2));
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, state->editor->register_effect_package(pkg_id, std::filesystem::path(local_path)));
  return make_undefined(env);
}

napi_value napi_editor_unregister_effect_package(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string pkg_id = get_string(env, arg_at(argv, 1));
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor != nullptr) {
    state->editor->unregister_effect_package(pkg_id);
  }
  return make_undefined(env);
}

napi_value napi_editor_clone(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_int64(env, 0);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_int64(env, 0);
  }
  auto cloned = state->editor->clone();
  if (!cloned) {
    throw_if_error(env, cloned.error());
    return make_int64(env, 0);
  }
  auto new_state = std::make_shared<EditorState>();
  new_state->prefer_gpu = state->prefer_gpu;
  new_state->editor = std::shared_ptr<yacut::editor::YACutEditor>(std::move(cloned.value()));
  return make_int64(env, register_editor_state(std::move(new_state)));
}

napi_value napi_editor_is_loaded(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->loaded());
}

napi_value napi_editor_duration_ms(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_double(env, 0.0);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_double(env, state->editor != nullptr ? ns_to_ms(state->editor->duration()) : 0.0);
}

napi_value napi_editor_canvas_width(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_int32(env, 0);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_int32(env, state->editor != nullptr
                             ? static_cast<std::int32_t>(state->editor->canvas_width())
                             : 0);
}

napi_value napi_editor_canvas_height(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_int32(env, 0);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_int32(env, state->editor != nullptr
                             ? static_cast<std::int32_t>(state->editor->canvas_height())
                             : 0);
}

napi_value napi_editor_fps_num(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_int32(env, 30);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_int32(env, state->editor != nullptr
                             ? static_cast<std::int32_t>(state->editor->fps().num)
                             : 30);
}

napi_value napi_editor_fps_den(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_int32(env, 1);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_int32(env, state->editor != nullptr
                             ? static_cast<std::int32_t>(state->editor->fps().den)
                             : 1);
}

napi_value napi_editor_warnings(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_string_array(env, {});
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_string_array(env, {});
  }
  return make_string_array(env, state->editor->warnings());
}

napi_value napi_editor_current_target(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_int32(env, 0);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_int32(env, 0);
  }
  switch (state->editor->current_target()) {
    case yacut::editor::EditorTarget::player:
      return make_int32(env, 1);
    case yacut::editor::EditorTarget::exporter:
      return make_int32(env, 2);
    case yacut::editor::EditorTarget::grabber:
      return make_int32(env, 3);
    case yacut::editor::EditorTarget::none:
    default:
      return make_int32(env, 0);
  }
}

napi_value napi_editor_using_gpu_renderer(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->using_gpu_renderer());
}

napi_value napi_editor_using_vulkan_surface(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    surf = state->surface;
  }
  return make_bool(env, surf != nullptr && surf->using_vulkan());
}

napi_value napi_editor_presented_frames(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_int64(env, 0);
  }
  std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    surf = state->surface;
  }
  return make_int64(env, surf != nullptr ? static_cast<std::int64_t>(surf->presented()) : 0);
}

napi_value napi_editor_hit_test(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 4);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_null(env);
  }
  const double ms = get_double(env, arg_at(argv, 1), 0.0);
  const double norm_x = get_double(env, arg_at(argv, 2), 0.0);
  const double norm_y = get_double(env, arg_at(argv, 3), 0.0);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_null(env);
  }
  const auto hit = state->editor->hit_test(ms_to_ns(std::max(0.0, ms)), norm_x, norm_y);
  if (!hit.has_value()) {
    return make_null(env);
  }
  return make_clip_bounds(env, *hit, state->editor->canvas_width(), state->editor->canvas_height());
}

napi_value napi_editor_query_layer_bounds(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  napi_value arr = nullptr;
  napi_create_array(env, &arr);
  if (state == nullptr) {
    return arr;
  }
  const double ms = get_double(env, arg_at(argv, 1), 0.0);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return arr;
  }
  const auto list = state->editor->query_layer_bounds(ms_to_ns(std::max(0.0, ms)));
  const auto cw = state->editor->canvas_width();
  const auto ch = state->editor->canvas_height();
  for (std::size_t i = 0; i < list.size(); ++i) {
    napi_set_element(env, arr, static_cast<std::uint32_t>(i),
                     make_clip_bounds(env, list[i], cw, ch));
  }
  return arr;
}

napi_value napi_editor_dump_plan(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_string(env, "");
  }
  const bool has_ms = !is_null_or_undefined(env, arg_at(argv, 1));
  const double ms = has_ms ? get_double(env, arg_at(argv, 1), 0.0) : 0.0;
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_string(env, "");
  }
  const std::string dump =
      has_ms ? state->editor->dump_plan(ms_to_ns(std::max(0.0, ms))) : state->editor->dump_plan();
  return make_string(env, dump);
}

napi_value napi_editor_attach_player(napi_env env, napi_callback_info info) {
  // args: (handle, isRetarget, surfaceId, width, height, playerConfig?)
  const auto argv = get_args(env, info, 6);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool is_retarget = get_bool(env, arg_at(argv, 1), false);
  const std::string surface_id = get_string(env, arg_at(argv, 2));
  std::int32_t req_width = get_int32(env, arg_at(argv, 3), 0);
  std::int32_t req_height = get_int32(env, arg_at(argv, 4), 0);
  napi_value cfg_obj = arg_at(argv, 5);

  if (surface_id.empty()) {
    throw_yacut_error(env, SdkErrorCode::kInvalidArgument, "XComponent surfaceId is empty");
    return make_undefined(env);
  }

  ScopedOhosNativeWindow window;
  std::uint32_t xc_w = 0;
  std::uint32_t xc_h = 0;
  if (!xcomponent_lookup_surface(surface_id, window, xc_w, xc_h) || !window) {
    throw_yacut_error(env, SdkErrorCode::kNotReady,
                      "XComponent native window is not ready for surfaceId");
    return make_undefined(env);
  }

  const std::uint32_t width =
      req_width > 0 ? static_cast<std::uint32_t>(req_width) : std::max<std::uint32_t>(1U, xc_w);
  const std::uint32_t height =
      req_height > 0 ? static_cast<std::uint32_t>(req_height) : std::max<std::uint32_t>(1U, xc_h);

  const std::int32_t fps_num = get_prop_int32(env, cfg_obj, "fpsNum", 0);
  const std::int32_t fps_den = get_prop_int32(env, cfg_obj, "fpsDen", 0);
  const bool loop = get_prop_bool(env, cfg_obj, "loop", false);
  const float initial_volume =
      static_cast<float>(get_prop_double(env, cfg_obj, "initialVolume", 1.0));
  const bool initial_muted = get_prop_bool(env, cfg_obj, "initialMuted", false);
  const auto cpp_fill_mode = to_cpp_fill_mode(get_prop_int32(env, cfg_obj, "fillMode", 0));
  const float preview_scale =
      static_cast<float>(get_prop_double(env, cfg_obj, "previewScale", 1.0));
  const bool enable_audio = get_prop_bool(env, cfg_obj, "enableAudio", true);
  const bool allow_silent_fallback = get_prop_bool(env, cfg_obj, "allowSilentAudioFallback", true);

  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }

    yacut::platform::ohos::OhosSurfaceConfig surf_cfg{};
    surf_cfg.native_window = window.get();
    surf_cfg.width = width;
    surf_cfg.height = height;
    surf_cfg.fill_mode = cpp_fill_mode;
    surf_cfg.prefer_vulkan = state->prefer_gpu;
    surf_cfg.enable_hdr = false;

    auto surface = std::make_shared<yacut::platform::ohos::OhosVideoSurface>(surf_cfg);
    surface->set_backgrounded(state->backgrounded);

    std::shared_ptr<yacut::platform::ohos::OhosAudioOutput> audio_out;
    if (enable_audio) {
      audio_out = std::make_shared<yacut::platform::ohos::OhosAudioOutput>();
    }

    yacut::editor::PlayerConfig player_cfg{};
    if (fps_num > 0 && fps_den > 0) {
      player_cfg.fps = yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                                static_cast<std::uint32_t>(fps_den)};
    }
    player_cfg.fill_mode = cpp_fill_mode;
    player_cfg.preview_scale = std::clamp(preview_scale, 0.1F, 1.0F);
    player_cfg.allow_silent_audio_fallback = allow_silent_fallback;

    const auto st = is_retarget ? state->editor->retarget_to_player(surface, audio_out, player_cfg)
                                : state->editor->attach_surface(surface, audio_out, player_cfg);
    if (!st.ok()) {
      surface->clear_native_window();
      throw_if_error(env, st);
      return make_undefined(env);
    }

    prev_surface_id = state->bound_surface_id;
    state->surface = std::move(surface);
    state->audio_output = std::move(audio_out);
    state->bound_surface_id = surface_id;
    state->last_fill_mode = cpp_fill_mode;
    state->last_enable_audio = enable_audio;
    state->last_player_config = player_cfg;
    state->is_scrubbing.store(false, std::memory_order_relaxed);
    state->last_error.store(static_cast<std::uint16_t>(yacut::core::ErrorCode::none),
                            std::memory_order_relaxed);

    if (loop) {
      static_cast<void>(state->editor->player().set_loop(true));
      state->last_loop.store(true, std::memory_order_relaxed);
    }
    if (initial_volume != 1.0F) {
      static_cast<void>(state->editor->player().set_volume(initial_volume));
      state->last_volume.store(initial_volume, std::memory_order_relaxed);
    }
    if (initial_muted) {
      static_cast<void>(state->editor->player().set_mute(true));
      state->last_muted.store(true, std::memory_order_relaxed);
    }
  }

  if (!prev_surface_id.empty() && prev_surface_id != surface_id) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  xcomponent_bind_editor(surface_id, state);
  return make_undefined(env);
}

napi_value napi_editor_attach_exporter(napi_env env, napi_callback_info info) {
  // args: (handle, isRetarget, exportConfig)
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool is_retarget = get_bool(env, arg_at(argv, 1), false);
  napi_value cfg_obj = arg_at(argv, 2);

  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }
    const auto cpp_cfg = parse_export_config(env, cfg_obj, *state->editor);
    const auto st = is_retarget ? state->editor->retarget_to_exporter(cpp_cfg)
                                : state->editor->attach_exporter(cpp_cfg);
    if (st.ok() && is_retarget) {
      prev_surface_id = std::move(state->bound_surface_id);
      if (state->surface != nullptr) {
        state->surface->clear_native_window();
        state->surface.reset();
      }
      state->audio_output.reset();
    }
    throw_if_error(env, st);
  }
  if (!prev_surface_id.empty()) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  return make_undefined(env);
}

napi_value napi_editor_attach_grabber(napi_env env, napi_callback_info info) {
  // args: (handle, isRetarget, preferredImageEncoder?)
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool is_retarget = get_bool(env, arg_at(argv, 1), false);
  yacut::editor::GrabberConfig cfg{};
  if (!is_null_or_undefined(env, arg_at(argv, 2))) {
    cfg.preferred_image_encoder = get_string(env, arg_at(argv, 2));
  }
  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }
    const auto st = is_retarget ? state->editor->retarget_to_grabber(cfg)
                                : state->editor->attach_grabber(cfg);
    if (st.ok() && is_retarget) {
      prev_surface_id = std::move(state->bound_surface_id);
      if (state->surface != nullptr) {
        state->surface->clear_native_window();
        state->surface.reset();
      }
      state->audio_output.reset();
    }
    throw_if_error(env, st);
  }
  if (!prev_surface_id.empty()) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  return make_undefined(env);
}

napi_value napi_editor_detach_target(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }
    const auto st = state->editor->detach_target();
    if (st.ok()) {
      prev_surface_id = std::move(state->bound_surface_id);
      if (state->surface != nullptr) {
        state->surface->clear_native_window();
        state->surface.reset();
      }
      state->audio_output.reset();
      state->is_scrubbing.store(false, std::memory_order_relaxed);
    }
    throw_if_error(env, st);
  }
  if (!prev_surface_id.empty()) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  return make_undefined(env);
}

napi_value napi_editor_release_resources(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      return make_undefined(env);
    }
    const auto st = state->editor->release_resources();
    prev_surface_id = std::move(state->bound_surface_id);
    if (state->surface != nullptr) {
      state->surface->clear_native_window();
      state->surface.reset();
    }
    state->audio_output.reset();
    state->is_scrubbing.store(false, std::memory_order_relaxed);
    if (state->metrics_sink != nullptr) {
      state->metrics_sink->clear();
    }
    throw_if_error(env, st);
  }
  if (!prev_surface_id.empty()) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  return make_undefined(env);
}

napi_value napi_editor_suspend(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::int32_t level = get_int32(env, arg_at(argv, 1), 0);
  const auto cpp_level =
      (level == 1) ? yacut::editor::SuspendLevel::deep : yacut::editor::SuspendLevel::light;
  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }
    const auto st = state->editor->suspend(cpp_level);
    if (st.ok()) {
      prev_surface_id = std::move(state->bound_surface_id);
      if (state->surface != nullptr) {
        state->surface->clear_native_window();
        state->surface.reset();
      }
      state->is_scrubbing.store(false, std::memory_order_relaxed);
      if (cpp_level == yacut::editor::SuspendLevel::deep) {
        state->audio_output.reset();
        if (state->metrics_sink != nullptr) {
          state->metrics_sink->clear();
        }
      }
    }
    throw_if_error(env, st);
  }
  if (!prev_surface_id.empty()) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  return make_undefined(env);
}

napi_value napi_editor_resume_player(napi_env env, napi_callback_info info) {
  // args: (handle, surfaceId, width, height, playerConfig?, resumePlayback?)
  const auto argv = get_args(env, info, 6);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string surface_id = get_string(env, arg_at(argv, 1));
  const std::int32_t req_width = get_int32(env, arg_at(argv, 2), 0);
  const std::int32_t req_height = get_int32(env, arg_at(argv, 3), 0);
  napi_value cfg_obj = arg_at(argv, 4);
  const bool explicit_cfg = !is_null_or_undefined(env, cfg_obj);
  const bool resume_playback = get_bool(env, arg_at(argv, 5), true);

  ScopedOhosNativeWindow window;
  std::uint32_t xc_w = 0;
  std::uint32_t xc_h = 0;
  if (surface_id.empty() || !xcomponent_lookup_surface(surface_id, window, xc_w, xc_h) || !window) {
    throw_yacut_error(env, SdkErrorCode::kNotReady,
                      "XComponent native window is not ready for resumePlayer");
    return make_undefined(env);
  }

  const std::uint32_t width =
      req_width > 0 ? static_cast<std::uint32_t>(req_width) : std::max<std::uint32_t>(1U, xc_w);
  const std::uint32_t height =
      req_height > 0 ? static_cast<std::uint32_t>(req_height) : std::max<std::uint32_t>(1U, xc_h);

  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }

    const auto cpp_fill_mode =
        explicit_cfg ? to_cpp_fill_mode(get_prop_int32(env, cfg_obj, "fillMode", 0))
                     : state->last_fill_mode;

    yacut::platform::ohos::OhosSurfaceConfig surf_cfg{};
    surf_cfg.native_window = window.get();
    surf_cfg.width = width;
    surf_cfg.height = height;
    surf_cfg.fill_mode = cpp_fill_mode;
    surf_cfg.prefer_vulkan = state->prefer_gpu;
    surf_cfg.enable_hdr = false;

    auto surface = std::make_shared<yacut::platform::ohos::OhosVideoSurface>(surf_cfg);
    surface->set_backgrounded(state->backgrounded);

    const bool want_audio =
        explicit_cfg ? get_prop_bool(env, cfg_obj, "enableAudio", true) : state->last_enable_audio;
    std::shared_ptr<yacut::platform::ohos::OhosAudioOutput> audio_out;
    if (want_audio) {
      audio_out = state->audio_output != nullptr
                      ? state->audio_output
                      : std::make_shared<yacut::platform::ohos::OhosAudioOutput>();
    }

    yacut::editor::PlayerConfig player_cfg = state->last_player_config;
    if (explicit_cfg) {
      player_cfg = yacut::editor::PlayerConfig{};
      const std::int32_t fps_num = get_prop_int32(env, cfg_obj, "fpsNum", 0);
      const std::int32_t fps_den = get_prop_int32(env, cfg_obj, "fpsDen", 0);
      if (fps_num > 0 && fps_den > 0) {
        player_cfg.fps = yacut::core::RationalFps{static_cast<std::uint32_t>(fps_num),
                                                  static_cast<std::uint32_t>(fps_den)};
      }
      player_cfg.fill_mode = cpp_fill_mode;
      player_cfg.preview_scale =
          std::clamp(static_cast<float>(get_prop_double(env, cfg_obj, "previewScale", 1.0)), 0.1F,
                     1.0F);
      player_cfg.allow_silent_audio_fallback =
          get_prop_bool(env, cfg_obj, "allowSilentAudioFallback", true);
    }

    const auto st =
        state->editor->resume_player(surface, audio_out, player_cfg, resume_playback);
    if (!st.ok()) {
      surface->clear_native_window();
      throw_if_error(env, st);
      return make_undefined(env);
    }

    prev_surface_id = state->bound_surface_id;
    state->surface = std::move(surface);
    state->audio_output = std::move(audio_out);
    state->bound_surface_id = surface_id;
    state->last_fill_mode = cpp_fill_mode;
    state->last_enable_audio = want_audio;
    state->last_player_config = player_cfg;
    state->last_error.store(static_cast<std::uint16_t>(yacut::core::ErrorCode::none),
                            std::memory_order_relaxed);

    if (explicit_cfg) {
      const bool loop = get_prop_bool(env, cfg_obj, "loop", false);
      const float vol = static_cast<float>(get_prop_double(env, cfg_obj, "initialVolume", 1.0));
      const bool muted = get_prop_bool(env, cfg_obj, "initialMuted", false);
      static_cast<void>(state->editor->player().set_loop(loop));
      static_cast<void>(state->editor->player().set_volume(vol));
      static_cast<void>(state->editor->player().set_mute(muted));
      state->last_loop.store(loop, std::memory_order_relaxed);
      state->last_volume.store(vol, std::memory_order_relaxed);
      state->last_muted.store(muted, std::memory_order_relaxed);
    }
  }
  if (!prev_surface_id.empty() && prev_surface_id != surface_id) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  xcomponent_bind_editor(surface_id, state);
  return make_undefined(env);
}

napi_value napi_editor_replace_surface(napi_env env, napi_callback_info info) {
  // args: (handle, surfaceId | null, width?, height?)
  const auto argv = get_args(env, info, 4);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool detaching = is_null_or_undefined(env, arg_at(argv, 1));
  const std::string surface_id = detaching ? std::string{} : get_string(env, arg_at(argv, 1));

  if (detaching || surface_id.empty()) {
    std::string prev_surface_id;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      prev_surface_id = std::move(state->bound_surface_id);
      if (state->editor != nullptr) {
        const auto st = state->editor->replace_surface(nullptr);
        if (state->surface != nullptr) {
          state->surface->clear_native_window();
          state->surface.reset();
        }
        throw_if_error(env, st);
      } else if (state->surface != nullptr) {
        state->surface->clear_native_window();
        state->surface.reset();
      }
    }
    if (!prev_surface_id.empty()) {
      xcomponent_unbind_editor(prev_surface_id, state.get());
    }
    return make_undefined(env);
  }

  ScopedOhosNativeWindow window;
  std::uint32_t xc_w = 0;
  std::uint32_t xc_h = 0;
  if (!xcomponent_lookup_surface(surface_id, window, xc_w, xc_h) || !window) {
    throw_yacut_error(env, SdkErrorCode::kNotReady,
                      "XComponent native window is not ready for replaceSurface");
    return make_undefined(env);
  }

  const std::int32_t req_width = get_int32(env, arg_at(argv, 2), 0);
  const std::int32_t req_height = get_int32(env, arg_at(argv, 3), 0);
  const std::uint32_t width =
      req_width > 0 ? static_cast<std::uint32_t>(req_width) : std::max<std::uint32_t>(1U, xc_w);
  const std::uint32_t height =
      req_height > 0 ? static_cast<std::uint32_t>(req_height) : std::max<std::uint32_t>(1U, xc_h);

  std::string prev_surface_id;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor == nullptr) {
      throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
      return make_undefined(env);
    }
    yacut::platform::ohos::OhosSurfaceConfig surf_cfg{};
    surf_cfg.native_window = window.get();
    surf_cfg.width = width;
    surf_cfg.height = height;
    surf_cfg.fill_mode = state->last_fill_mode;
    surf_cfg.prefer_vulkan = state->prefer_gpu;
    surf_cfg.enable_hdr = false;

    auto surface = std::make_shared<yacut::platform::ohos::OhosVideoSurface>(surf_cfg);
    surface->set_backgrounded(state->backgrounded);

    const auto st = state->editor->replace_surface(surface);
    if (!st.ok()) {
      surface->clear_native_window();
      throw_if_error(env, st);
      return make_undefined(env);
    }
    prev_surface_id = state->bound_surface_id;
    if (state->surface != nullptr) {
      state->surface->clear_native_window();
    }
    state->surface = std::move(surface);
    state->bound_surface_id = surface_id;
  }
  if (!prev_surface_id.empty() && prev_surface_id != surface_id) {
    xcomponent_unbind_editor(prev_surface_id, state.get());
  }
  xcomponent_bind_editor(surface_id, state);
  return make_undefined(env);
}

napi_value napi_editor_resize_surface(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 3);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::uint32_t w = static_cast<std::uint32_t>(std::max<std::int32_t>(1, get_int32(env, arg_at(argv, 1), 1)));
  const std::uint32_t h = static_cast<std::uint32_t>(std::max<std::int32_t>(1, get_int32(env, arg_at(argv, 2), 1)));
  std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    surf = state->surface;
  }
  if (surf != nullptr) {
    surf->on_surface_resized(w, h);
  }
  return make_undefined(env);
}

napi_value napi_editor_set_surface_fill_mode(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  const auto cpp_mode = to_cpp_fill_mode(get_int32(env, arg_at(argv, 1), 0));
  std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->last_fill_mode = cpp_mode;
    surf = state->surface;
  }
  if (surf != nullptr) {
    surf->set_fill_mode(cpp_mode);
  }
  return make_undefined(env);
}

napi_value napi_editor_set_backgrounded(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool bg = get_bool(env, arg_at(argv, 1), false);
  std::shared_ptr<yacut::platform::ohos::OhosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->backgrounded = bg;
    surf = state->surface;
  }
  if (surf != nullptr) {
    surf->set_backgrounded(bg);
  }
  return make_undefined(env);
}

napi_value napi_editor_trim_memory(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor != nullptr) {
    state->editor->trim_memory();
  }
  return make_undefined(env);
}

napi_value napi_editor_set_runtime_event_callback(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_undefined(env);
  }
  if (state->runtime_event_tsfn != nullptr) {
    state->runtime_event_tsfn->reset();
    state->runtime_event_tsfn.reset();
  }
  napi_value js_cb = arg_at(argv, 1);
  if (is_null_or_undefined(env, js_cb)) {
    state->editor->set_runtime_event_callback({});
    return make_undefined(env);
  }
  auto tsfn = TsfnCallback<RuntimeEventPayload>::create(
      env, js_cb, "YACutRuntimeEvent", &dispatch_runtime_event_js);
  if (tsfn == nullptr) {
    state->editor->set_runtime_event_callback({});
    return make_undefined(env);
  }
  state->runtime_event_tsfn = tsfn;
  std::weak_ptr<EditorState> weak_state = state;
  state->editor->set_runtime_event_callback(
      [tsfn, weak_state](const yacut::editor::RuntimeEvent& event) {
        auto locked = weak_state.lock();
        if (locked == nullptr || locked->closed.load(std::memory_order_acquire)) {
          return;
        }
        if (!event.status.ok()) {
          locked->last_error.store(static_cast<std::uint16_t>(event.status.error()),
                                   std::memory_order_relaxed);
        }
        RuntimeEventPayload payload{};
        payload.kind = to_runtime_event_kind(event.kind);
        payload.error_code = static_cast<std::int32_t>(
            event.status.ok() ? SdkErrorCode::kOk : to_sdk_error_code(event.status.error()));
        if (!event.status.ok()) {
          payload.message = std::string(yacut::core::error_message(event.status.error()));
        }
        tsfn->call(std::move(payload));
      });
  return make_undefined(env);
}

napi_value napi_editor_set_perf_metrics_enabled(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool enabled = get_bool(env, arg_at(argv, 1), false);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_undefined(env);
  }
  if (enabled) {
    if (state->metrics_sink == nullptr) {
      state->metrics_sink = std::make_shared<HudMetricsSink>();
      state->metrics = std::make_shared<yacut::core::Metrics>(state->metrics_sink);
    }
    state->editor->set_metrics(state->metrics);
  } else {
    state->editor->set_metrics(nullptr);
    if (state->metrics_sink != nullptr) {
      state->metrics_sink->clear();
    }
    state->metrics.reset();
    state->metrics_sink.reset();
  }
  return make_undefined(env);
}

napi_value napi_editor_poll_perf_metrics(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  napi_value arr = nullptr;
  napi_create_array(env, &arr);
  if (state == nullptr) {
    return arr;
  }
  std::shared_ptr<HudMetricsSink> sink;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    sink = state->metrics_sink;
  }
  if (sink == nullptr) {
    return arr;
  }
  const auto items = sink->latest();
  for (std::size_t i = 0; i < items.size(); ++i) {
    napi_set_element(env, arr, static_cast<std::uint32_t>(i), make_perf_metric(env, items[i]));
  }
  return arr;
}

// ---- Player N-API Methods ----

napi_value napi_player_prepare(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const double ms = get_double(env, arg_at(argv, 1), -1.0);
  const bool wait_ready = get_bool(env, arg_at(argv, 2), true);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  yacut::editor::PrepareOptions opts{};
  if (ms >= 0.0) {
    opts.position = ms_to_ns(ms);
  }
  opts.wait_ready = wait_ready;
  throw_if_error(env, state->editor->player().prepare(opts));
  return make_undefined(env);
}

napi_value napi_player_play(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  const auto st = state->editor->player().play();
  if (st.ok()) {
    state->is_scrubbing.store(false, std::memory_order_relaxed);
    state->last_error.store(static_cast<std::uint16_t>(yacut::core::ErrorCode::none),
                            std::memory_order_relaxed);
  }
  throw_if_error(env, st);
  return make_undefined(env);
}

napi_value napi_player_pause(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, state->editor->player().pause());
  return make_undefined(env);
}

napi_value napi_player_stop(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  state->is_scrubbing.store(false, std::memory_order_relaxed);
  throw_if_error(env, state->editor->player().stop());
  return make_undefined(env);
}

napi_value napi_player_seek(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const double ms = get_double(env, arg_at(argv, 1), 0.0);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, state->editor->player().seek(ms_to_ns(std::max(0.0, ms))));
  return make_undefined(env);
}

napi_value napi_player_begin_scrub(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  const auto st = state->editor->player().begin_scrub();
  if (st.ok()) {
    state->is_scrubbing.store(true, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
  return make_undefined(env);
}

napi_value napi_player_scrub(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const double ms = get_double(env, arg_at(argv, 1), 0.0);
  const std::int32_t accuracy = get_int32(env, arg_at(argv, 2), 0);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  yacut::editor::ScrubOptions opts{};
  switch (accuracy) {
    case 1:
      opts.accuracy = yacut::editor::ScrubAccuracy::keyframe;
      break;
    case 2:
      opts.accuracy = yacut::editor::ScrubAccuracy::exact;
      break;
    case 0:
    default:
      opts.accuracy = yacut::editor::ScrubAccuracy::auto_velocity;
      break;
  }
  throw_if_error(env, state->editor->player().scrub_to(ms_to_ns(std::max(0.0, ms)), opts));
  return make_undefined(env);
}

napi_value napi_player_end_scrub(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::optional<std::chrono::nanoseconds> final_pos;
  if (!is_null_or_undefined(env, arg_at(argv, 1))) {
    final_pos = ms_to_ns(std::max(0.0, get_double(env, arg_at(argv, 1), 0.0)));
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  const auto st = state->editor->player().end_scrub(final_pos);
  state->is_scrubbing.store(false, std::memory_order_relaxed);
  throw_if_error(env, st);
  return make_undefined(env);
}

napi_value napi_player_set_looping(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool loop = get_bool(env, arg_at(argv, 1), false);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  const auto st = state->editor->player().set_loop(loop);
  if (st.ok()) {
    state->last_loop.store(loop, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
  return make_undefined(env);
}

napi_value napi_player_set_volume(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const float vol = static_cast<float>(get_double(env, arg_at(argv, 1), 1.0));
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  const auto st = state->editor->player().set_volume(vol);
  if (st.ok()) {
    state->last_volume.store(vol, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
  return make_undefined(env);
}

napi_value napi_player_set_muted(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const bool muted = get_bool(env, arg_at(argv, 1), false);
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  const auto st = state->editor->player().set_mute(muted);
  if (st.ok()) {
    state->last_muted.store(muted, std::memory_order_relaxed);
  }
  throw_if_error(env, st);
  return make_undefined(env);
}

napi_value napi_player_set_progress_callback(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_undefined(env);
  }
  if (state->player_progress_tsfn != nullptr) {
    state->player_progress_tsfn->reset();
    state->player_progress_tsfn.reset();
  }
  napi_value js_cb = arg_at(argv, 1);
  if (is_null_or_undefined(env, js_cb)) {
    state->editor->player().set_progress_callback({});
    return make_undefined(env);
  }
  auto tsfn = TsfnCallback<PlaybackSnapshotPayload>::create(
      env, js_cb, "YACutPlayerProgress", &dispatch_player_progress_js);
  if (tsfn == nullptr) {
    state->editor->player().set_progress_callback({});
    return make_undefined(env);
  }
  state->player_progress_tsfn = tsfn;
  std::weak_ptr<EditorState> weak_state = state;
  state->editor->player().set_progress_callback(
      [tsfn, weak_state](const yacut::core::TransportSnapshot& snap) {
        auto locked = weak_state.lock();
        if (locked == nullptr || locked->closed.load(std::memory_order_acquire)) {
          return;
        }
        PlaybackSnapshotPayload payload{};
        payload.transport = snap;
        payload.looping = locked->last_loop.load(std::memory_order_relaxed);
        payload.volume = locked->last_volume.load(std::memory_order_relaxed);
        payload.muted = locked->last_muted.load(std::memory_order_relaxed);
        payload.presented = 0ULL;
        payload.scrubbing = locked->is_scrubbing.load(std::memory_order_relaxed);
        payload.last_error = static_cast<yacut::core::ErrorCode>(
            locked->last_error.load(std::memory_order_relaxed));
        tsfn->call(std::move(payload));
      });
  return make_undefined(env);
}

napi_value napi_player_snapshot(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  PlaybackSnapshotPayload payload{};
  if (state != nullptr) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->editor != nullptr) {
      payload.transport = state->editor->player().snapshot();
      payload.looping = state->editor->player().loop_enabled();
      payload.volume = state->last_volume.load(std::memory_order_relaxed);
      payload.muted = state->last_muted.load(std::memory_order_relaxed);
      payload.presented = state->surface != nullptr ? state->surface->presented() : 0ULL;
      payload.scrubbing = state->is_scrubbing.load(std::memory_order_relaxed);
      payload.last_error = static_cast<yacut::core::ErrorCode>(
          state->last_error.load(std::memory_order_relaxed));
    }
  }
  return make_playback_snapshot(env, payload);
}

napi_value napi_player_is_looping(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->player().loop_enabled());
}

napi_value napi_player_duration_ms(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_double(env, 0.0);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_double(env, state->editor != nullptr ? ns_to_ms(state->editor->player().duration())
                                                   : 0.0);
}

napi_value napi_player_is_active(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->player().active());
}

napi_value napi_player_is_silent_audio_fallback(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr &&
                            state->editor->player().silent_audio_fallback());
}

// ---- Exporter N-API Methods ----

napi_value napi_checkpoint_from_json(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  const std::string json = get_string(env, arg_at(argv, 0));
  if (json.empty()) {
    throw_yacut_error(env, SdkErrorCode::kInvalidArgument, "Export checkpoint JSON is empty");
    return make_undefined(env);
  }
  auto parsed = yacut::editor::ExportCheckpoint::from_json(json);
  if (!parsed) {
    throw_if_error(env, parsed.error());
    return make_undefined(env);
  }
  return make_export_checkpoint(env, parsed.value());
}

napi_value napi_discard_checkpoint(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  const std::string json = get_string(env, arg_at(argv, 0));
  if (!json.empty()) {
    auto parsed = yacut::editor::ExportCheckpoint::from_json(json);
    if (parsed) {
      yacut::editor::YACutExporter::discard_checkpoint(parsed.value());
    }
  }
  return make_undefined(env);
}

napi_value napi_exporter_set_progress_callback(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    return make_undefined(env);
  }
  state->editor->exporter().set_progress_callback(
      make_export_progress_cb(env, arg_at(argv, 1), state));
  return make_undefined(env);
}

napi_value napi_exporter_start(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 2);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  auto cb = make_export_progress_cb(env, arg_at(argv, 1), state);
  throw_if_error(env, state->editor->exporter().start(std::move(cb)));
  return make_undefined(env);
}

napi_value napi_exporter_pause_and_checkpoint(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  auto cp = ed->exporter().pause_and_checkpoint();
  if (!cp) {
    throw_if_error(env, cp.error());
    return make_undefined(env);
  }
  return make_export_checkpoint(env, cp.value());
}

napi_value napi_exporter_start_from_checkpoint(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string json = get_string(env, arg_at(argv, 1));
  auto parsed = yacut::editor::ExportCheckpoint::from_json(json);
  if (!parsed) {
    throw_if_error(env, parsed.error());
    return make_undefined(env);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  auto cb = make_export_progress_cb(env, arg_at(argv, 2), state);
  throw_if_error(env,
                 state->editor->exporter().start_from_checkpoint(parsed.value(), std::move(cb)));
  return make_undefined(env);
}

napi_value napi_exporter_cancel(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, ed->exporter().cancel());
  return make_undefined(env);
}

napi_value napi_exporter_wait(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, ed->exporter().wait());
  return make_undefined(env);
}

napi_value napi_exporter_snapshot(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_export_snapshot(env, yacut::editor::ExportSnapshot{});
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    return make_export_snapshot(env, yacut::editor::ExportSnapshot{});
  }
  return make_export_snapshot(env, ed->exporter().snapshot());
}

napi_value napi_exporter_is_active(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->exporter().active());
}

napi_value napi_exporter_is_running(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  return make_bool(env, ed != nullptr && ed->exporter().running());
}

// ---- Grabber N-API Methods ----

napi_value napi_grabber_is_active(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->grabber().active());
}

napi_value napi_grabber_is_batch_running(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = lookup_editor_state(get_int64(env, arg_at(argv, 0), 0));
  if (state == nullptr) {
    return make_bool(env, false);
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return make_bool(env, state->editor != nullptr && state->editor->grabber().batch_running());
}

napi_value napi_grabber_grab_bgra(napi_env env, napi_callback_info info) {
  // args: (handle, ptsMs, options?)
  const auto argv = get_args(env, info, 3);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const double pts_ms = get_double(env, arg_at(argv, 1), 0.0);
  napi_value opt_obj = arg_at(argv, 2);

  yacut::editor::GrabOptions opts{};
  opts.width = static_cast<std::uint32_t>(std::max<std::int32_t>(0, get_prop_int32(env, opt_obj, "width", 0)));
  opts.height = static_cast<std::uint32_t>(std::max<std::int32_t>(0, get_prop_int32(env, opt_obj, "height", 0)));
  opts.fill_mode = to_cpp_fill_mode(get_prop_int32(env, opt_obj, "fillMode", 0));
  opts.align_even = get_prop_bool(env, opt_obj, "alignEven", false);
  opts.keyframe_only = get_prop_bool(env, opt_obj, "keyframeOnly", false);

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  auto grabbed = state->editor->grabber().grab(ms_to_ns(std::max(0.0, pts_ms)), opts);
  if (!grabbed) {
    throw_if_error(env, grabbed.error());
    return make_undefined(env);
  }

  const auto& frame = grabbed.value();
  void* buf_data = nullptr;
  napi_value array_buf = nullptr;
  napi_create_arraybuffer(env, frame.pixels.size(), &buf_data, &array_buf);
  if (buf_data != nullptr && !frame.pixels.empty()) {
    std::memcpy(buf_data, frame.pixels.data(), frame.pixels.size());
  }

  napi_value obj = nullptr;
  napi_create_object(env, &obj);
  set_prop_int32(env, obj, "width", static_cast<std::int32_t>(frame.width));
  set_prop_int32(env, obj, "height", static_cast<std::int32_t>(frame.height));
  set_prop_int32(env, obj, "stride", static_cast<std::int32_t>(frame.stride));
  set_prop_double(env, obj, "ptsMs", ns_to_ms(frame.expect_pts));
  set_prop_double(env, obj, "actualPtsMs", ns_to_ms(frame.actual_pts));
  set_prop(env, obj, "pixels", array_buf);
  return obj;
}

napi_value napi_grabber_save_frame(napi_env env, napi_callback_info info) {
  // args: (handle, ptsMs, outputPath, format?, quality?, options?)
  const auto argv = get_args(env, info, 6);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const double pts_ms = get_double(env, arg_at(argv, 1), 0.0);
  const std::string output_path = get_string(env, arg_at(argv, 2));
  const std::int32_t format = get_int32(env, arg_at(argv, 3), 0);
  const std::int32_t quality = std::clamp<std::int32_t>(get_int32(env, arg_at(argv, 4), 90), 1, 100);
  napi_value opt_obj = arg_at(argv, 5);

  yacut::editor::GrabSaveOptions opts{};
  opts.grab.width = static_cast<std::uint32_t>(std::max<std::int32_t>(0, get_prop_int32(env, opt_obj, "width", 0)));
  opts.grab.height = static_cast<std::uint32_t>(std::max<std::int32_t>(0, get_prop_int32(env, opt_obj, "height", 0)));
  opts.grab.fill_mode = to_cpp_fill_mode(get_prop_int32(env, opt_obj, "fillMode", 0));
  opts.grab.align_even = get_prop_bool(env, opt_obj, "alignEven", false);
  opts.grab.keyframe_only = get_prop_bool(env, opt_obj, "keyframeOnly", false);
  opts.format = to_cpp_image_format(format);
  opts.jpeg_quality = quality;
  opts.webp_quality = quality;

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env,
                 state->editor->grabber().save(ms_to_ns(std::max(0.0, pts_ms)), output_path, opts));
  return make_undefined(env);
}

napi_value napi_grabber_save_contact_sheet(napi_env env, napi_callback_info info) {
  // args: (handle, outputPath, columns, rows, cellWidth, drawTimecode)
  const auto argv = get_args(env, info, 6);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  const std::string output_path = get_string(env, arg_at(argv, 1));
  yacut::editor::ContactSheetOptions opts{};
  opts.columns = static_cast<std::uint32_t>(std::max<std::int32_t>(1, get_int32(env, arg_at(argv, 2), 4)));
  opts.rows = static_cast<std::uint32_t>(std::max<std::int32_t>(1, get_int32(env, arg_at(argv, 3), 4)));
  opts.cell_width = static_cast<std::uint32_t>(std::max<std::int32_t>(64, get_int32(env, arg_at(argv, 4), 320)));
  opts.draw_timecode = get_bool(env, arg_at(argv, 5), true);

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->editor == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, state->editor->grabber().save_contact_sheet(output_path, opts));
  return make_undefined(env);
}

napi_value napi_grabber_cancel_batch(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, ed->grabber().cancel_batch());
  return make_undefined(env);
}

napi_value napi_grabber_wait_batch(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  auto state = require_editor_state(env, argv, 0);
  if (state == nullptr) {
    return make_undefined(env);
  }
  std::shared_ptr<yacut::editor::YACutEditor> ed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    ed = state->editor;
  }
  if (ed == nullptr) {
    throw_yacut_error(env, SdkErrorCode::kNotReady, "Editor is closed");
    return make_undefined(env);
  }
  throw_if_error(env, ed->grabber().wait_batch());
  return make_undefined(env);
}

// ---- MediaProbe & SDK Info ----

napi_value napi_sdk_version(napi_env env, napi_callback_info /*info*/) {
  return make_string(env, yacut::core::version());
}

napi_value napi_probe_media(napi_env env, napi_callback_info info) {
  const auto argv = get_args(env, info, 1);
  const std::string path = get_string(env, arg_at(argv, 0));
  if (path.empty()) {
    throw_yacut_error(env, SdkErrorCode::kInvalidArgument, "Media file path is empty");
    return make_undefined(env);
  }
  auto probed = yacut::editor::probe_media(path);
  if (!probed) {
    throw_if_error(env, probed.error());
    return make_undefined(env);
  }
  const auto& m = probed.value();
  napi_value obj = nullptr;
  napi_create_object(env, &obj);

  std::int32_t kind_val = 0;
  switch (m.kind) {
    case yacut::editor::MediaKind::video:
      kind_val = 1;
      break;
    case yacut::editor::MediaKind::audio:
      kind_val = 2;
      break;
    case yacut::editor::MediaKind::image:
      kind_val = 3;
      break;
    default:
      kind_val = 0;
      break;
  }

  std::int32_t fps_num = 0;
  std::int32_t fps_den = 1;
  std::string vcodec;
  bool is_hdr = false;
  std::int32_t rotation_cw = 0;
  if (m.video.has_value()) {
    fps_num = static_cast<std::int32_t>(m.video->fps.num);
    fps_den = static_cast<std::int32_t>(m.video->fps.den > 0 ? m.video->fps.den : 1U);
    vcodec = m.video->codec_name;
    is_hdr = (m.video->color.transfer == yacut::hal::TransferFunction::pq ||
              m.video->color.transfer == yacut::hal::TransferFunction::hlg);
    rotation_cw = static_cast<std::int32_t>(m.video->rotation_cw);
  }

  std::string acodec;
  std::int32_t audio_sr = 0;
  std::int32_t audio_ch = 0;
  if (m.audio.has_value()) {
    acodec = m.audio->codec_name;
    audio_sr = static_cast<std::int32_t>(m.audio->sample_rate);
    audio_ch = static_cast<std::int32_t>(m.audio->channel_count);
  }

  set_prop_int32(env, obj, "kind", kind_val);
  set_prop_string(env, obj, "containerFormat", m.container_format);
  set_prop_int64(env, obj, "fileSizeBytes", static_cast<std::int64_t>(m.file_size_bytes));
  set_prop_int64(env, obj, "bitrateBps", static_cast<std::int64_t>(m.bitrate_bps));
  set_prop_double(env, obj, "durationMs", ns_to_ms(m.duration));
  set_prop_int32(env, obj, "width", static_cast<std::int32_t>(m.width));
  set_prop_int32(env, obj, "height", static_cast<std::int32_t>(m.height));
  set_prop_int32(env, obj, "fpsNum", fps_num);
  set_prop_int32(env, obj, "fpsDen", fps_den);
  set_prop_bool(env, obj, "hasVideo", m.has_video());
  set_prop_bool(env, obj, "hasAudio", m.has_audio());
  set_prop_bool(env, obj, "hasSubtitles", m.has_subtitles());
  set_prop_string(env, obj, "videoCodec", vcodec);
  set_prop_string(env, obj, "audioCodec", acodec);
  set_prop_int32(env, obj, "audioSampleRate", audio_sr);
  set_prop_int32(env, obj, "audioChannels", audio_ch);
  set_prop_bool(env, obj, "isHdr", is_hdr);
  set_prop_int32(env, obj, "rotationCw", rotation_cw);
  return obj;
}

napi_value napi_list_export_presets(napi_env env, napi_callback_info /*info*/) {
  const auto presets = yacut::editor::list_export_presets();
  napi_value arr = nullptr;
  napi_create_array_with_length(env, presets.size(), &arr);
  for (std::size_t i = 0; i < presets.size(); ++i) {
    const auto& info = presets[i];
    const auto cfg = yacut::editor::make_export_config(info.id);
    napi_value item = nullptr;
    napi_create_object(env, &item);
    set_prop_string(env, item, "id", info.name);
    set_prop_string(env, item, "label", info.description);
    set_prop_string(env, item, "group", info.group);
    set_prop_string(env, item, "description", info.description);
    set_prop_string(env, item, "containerFormat", cfg.container.format);
    set_prop_int32(env, item, "width", static_cast<std::int32_t>(cfg.video.width));
    set_prop_int32(env, item, "height", static_cast<std::int32_t>(cfg.video.height));
    set_prop_int64(env, item, "videoBitrateBps",
                   static_cast<std::int64_t>(cfg.video.rate_control.target_bitrate_bps));
    set_prop_int64(env, item, "audioBitrateBps", static_cast<std::int64_t>(cfg.audio.bitrate_bps));
    if (info.target_lufs.has_value()) {
      set_prop_double(env, item, "targetLufs", static_cast<double>(*info.target_lufs));
    } else {
      set_prop(env, item, "targetLufs", make_undefined(env));
    }
    napi_set_element(env, arr, static_cast<std::uint32_t>(i), item);
  }
  return arr;
}

napi_property_descriptor make_method(const char* name, napi_callback cb) {
  return napi_property_descriptor{name, nullptr, cb, nullptr, nullptr, nullptr, napi_default,
                                  nullptr};
}

}  // namespace

void register_editor_exports(std::vector<napi_property_descriptor>& props) {
  const napi_property_descriptor methods[] = {
      // Editor
      make_method("editorCreate", napi_editor_create),
      make_method("editorClose", napi_editor_close),
      make_method("editorLoad", napi_editor_load),
      make_method("editorUpdateParams", napi_editor_update_params),
      make_method("editorRegisterEffectPackage", napi_editor_register_effect_package),
      make_method("editorUnregisterEffectPackage", napi_editor_unregister_effect_package),
      make_method("editorClone", napi_editor_clone),
      make_method("editorIsLoaded", napi_editor_is_loaded),
      make_method("editorDurationMs", napi_editor_duration_ms),
      make_method("editorCanvasWidth", napi_editor_canvas_width),
      make_method("editorCanvasHeight", napi_editor_canvas_height),
      make_method("editorFpsNum", napi_editor_fps_num),
      make_method("editorFpsDen", napi_editor_fps_den),
      make_method("editorWarnings", napi_editor_warnings),
      make_method("editorCurrentTarget", napi_editor_current_target),
      make_method("editorUsingGpuRenderer", napi_editor_using_gpu_renderer),
      make_method("editorUsingVulkanSurface", napi_editor_using_vulkan_surface),
      make_method("editorPresentedFrames", napi_editor_presented_frames),
      make_method("editorHitTest", napi_editor_hit_test),
      make_method("editorQueryLayerBounds", napi_editor_query_layer_bounds),
      make_method("editorDumpPlan", napi_editor_dump_plan),
      make_method("editorAttachPlayer", napi_editor_attach_player),
      make_method("editorAttachExporter", napi_editor_attach_exporter),
      make_method("editorAttachGrabber", napi_editor_attach_grabber),
      make_method("editorDetachTarget", napi_editor_detach_target),
      make_method("editorReleaseResources", napi_editor_release_resources),
      make_method("editorSuspend", napi_editor_suspend),
      make_method("editorResumePlayer", napi_editor_resume_player),
      make_method("editorReplaceSurface", napi_editor_replace_surface),
      make_method("editorResizeSurface", napi_editor_resize_surface),
      make_method("editorSetSurfaceFillMode", napi_editor_set_surface_fill_mode),
      make_method("editorSetBackgrounded", napi_editor_set_backgrounded),
      make_method("editorTrimMemory", napi_editor_trim_memory),
      make_method("editorSetRuntimeEventCallback", napi_editor_set_runtime_event_callback),
      make_method("editorSetPerfMetricsEnabled", napi_editor_set_perf_metrics_enabled),
      make_method("editorPollPerfMetrics", napi_editor_poll_perf_metrics),
      // Player
      make_method("playerPrepare", napi_player_prepare),
      make_method("playerPlay", napi_player_play),
      make_method("playerPause", napi_player_pause),
      make_method("playerStop", napi_player_stop),
      make_method("playerSeek", napi_player_seek),
      make_method("playerBeginScrub", napi_player_begin_scrub),
      make_method("playerScrub", napi_player_scrub),
      make_method("playerEndScrub", napi_player_end_scrub),
      make_method("playerSetLooping", napi_player_set_looping),
      make_method("playerSetVolume", napi_player_set_volume),
      make_method("playerSetMuted", napi_player_set_muted),
      make_method("playerSetProgressCallback", napi_player_set_progress_callback),
      make_method("playerSnapshot", napi_player_snapshot),
      make_method("playerIsLooping", napi_player_is_looping),
      make_method("playerDurationMs", napi_player_duration_ms),
      make_method("playerIsActive", napi_player_is_active),
      make_method("playerIsSilentAudioFallback", napi_player_is_silent_audio_fallback),
      // Exporter
      make_method("checkpointFromJson", napi_checkpoint_from_json),
      make_method("discardCheckpoint", napi_discard_checkpoint),
      make_method("exporterSetProgressCallback", napi_exporter_set_progress_callback),
      make_method("exporterStart", napi_exporter_start),
      make_method("exporterPauseAndCheckpoint", napi_exporter_pause_and_checkpoint),
      make_method("exporterStartFromCheckpoint", napi_exporter_start_from_checkpoint),
      make_method("exporterCancel", napi_exporter_cancel),
      make_method("exporterWait", napi_exporter_wait),
      make_method("exporterSnapshot", napi_exporter_snapshot),
      make_method("exporterIsActive", napi_exporter_is_active),
      make_method("exporterIsRunning", napi_exporter_is_running),
      // Grabber
      make_method("grabberIsActive", napi_grabber_is_active),
      make_method("grabberIsBatchRunning", napi_grabber_is_batch_running),
      make_method("grabberGrabBgra", napi_grabber_grab_bgra),
      make_method("grabberSaveFrame", napi_grabber_save_frame),
      make_method("grabberSaveContactSheet", napi_grabber_save_contact_sheet),
      make_method("grabberCancelBatch", napi_grabber_cancel_batch),
      make_method("grabberWaitBatch", napi_grabber_wait_batch),
      // MediaProbe & SDK
      make_method("sdkVersion", napi_sdk_version),
      make_method("probeMedia", napi_probe_media),
      make_method("listExportPresets", napi_list_export_presets),
  };
  props.insert(props.end(), std::begin(methods), std::end(methods));
}

}  // namespace yacut::ohos_napi
