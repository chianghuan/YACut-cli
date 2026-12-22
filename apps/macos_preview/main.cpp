// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// macOS 桌面播放测试：草稿或素材 → 编辑器 → AppKit 窗口。
// 公共播控、Scrub、指标聚合与后台 MP4 导出见 apps/preview_common/preview_host.hpp。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "preview_common/preview_host.hpp"
#include "yacut/platform/macos/cocoa_surface.hpp"
#include "yacut/platform/macos/coreaudio_output.hpp"
#include "yacut/sdk.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::Metrics;
using yacut::core::Status;
using yacut::editor::EditorConfig;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::platform::macos::DesktopAudioOutput;
using yacut::platform::macos::DesktopKey;
using yacut::platform::macos::DesktopSurfaceConfig;
using yacut::platform::macos::DesktopVideoSurface;
using yacut::platform::macos::ProgressOverlay;
using yacut::platform::macos::ScrubPhase;
using yacut::preview_common::ConsoleMetricsSink;
using yacut::preview_common::DesktopAssetOpener;
using yacut::preview_common::PreparedDraft;
using yacut::preview_common::PreviewAction;
using yacut::preview_common::PreviewActionController;
using yacut::preview_common::PreviewOptions;
using yacut::preview_common::ScrubController;
using yacut::preview_common::ScrubPhaseKind;

ScrubPhaseKind to_common_phase(ScrubPhase phase) noexcept {
  switch (phase) {
    case ScrubPhase::begin:
      return ScrubPhaseKind::begin;
    case ScrubPhase::move:
      return ScrubPhaseKind::move;
    case ScrubPhase::end:
      return ScrubPhaseKind::end;
  }
  return ScrubPhaseKind::end;
}

PreviewAction translate_desktop_key(DesktopKey key) noexcept {
  switch (key) {
    case DesktopKey::space:
      return PreviewAction::toggle_play_pause;
    case DesktopKey::r:
      return PreviewAction::seek_start;
    case DesktopKey::s:
      return PreviewAction::stop_and_rewind;
    case DesktopKey::e:
      return PreviewAction::export_mp4;
    case DesktopKey::m:
      return PreviewAction::toggle_mute;
    case DesktopKey::left:
      return PreviewAction::seek_back_1s;
    case DesktopKey::right:
      return PreviewAction::seek_forward_1s;
  }
  return PreviewAction::toggle_play_pause;
}

int run_editor(const PreviewOptions& options) {
  const std::optional<PreparedDraft> prepared = yacut::preview_common::prepare_draft(options);
  if (!prepared.has_value()) {
    return 3;
  }

  auto opener = std::make_shared<DesktopAssetOpener>();
  EditorConfig editor_config;
  editor_config.resource_root = prepared->resource_root;
  editor_config.asset_opener = opener;
  editor_config.fps = yacut::core::RationalFps{options.fps, 1};
  editor_config.prefer_gpu = options.prefer_gpu;
  if (options.enable_hdr) {
    editor_config.working_color_space = yacut::editor::WorkingColorSpace::bt2020_hdr;
    editor_config.working_precision = yacut::editor::WorkingPrecision::float16;
  }
  Expected<std::unique_ptr<YACutEditor>> created = YACutEditor::create(std::move(editor_config));
  if (!created) {
    std::cerr << "无法创建编辑器。\n";
    return 1;
  }
  YACutEditor& editor = *created.value();
  // 通过统一 SDK 入口注册当前平台原生能力（VideoToolbox / ImageIO 等）；不支持的码流自动回落 FFmpeg 软解。
  static_cast<void>(yacut::register_default_backends(editor.backends()));

  auto metrics_sink = std::make_shared<ConsoleMetricsSink>();
  auto metrics = std::make_shared<Metrics>(metrics_sink);
  editor.set_metrics(metrics);

  const Status loaded = editor.load(prepared->draft_json);
  if (!loaded.ok()) {
    std::cerr << "草稿加载失败。\n";
    return 4;
  }
  for (const std::string& warning : editor.warnings()) {
    std::cerr << "[草稿告警] " << warning << "\n";
  }
  if (editor.duration().count() <= 0) {
    std::cerr << "草稿没有可播放的视频片段。\n";
    return 4;
  }

  const std::string title =
      "YACut 桌面预览 - " + yacut::preview_common::utf8_path(prepared->display_name);
  DesktopSurfaceConfig surface_config;
  surface_config.width = editor.canvas_width();
  surface_config.height = editor.canvas_height();
  surface_config.title = title;
  surface_config.prefer_metal = options.prefer_gpu;
  // 先隐藏建窗，待 Metal 渲染器、CAMetalLayer 与首帧预呈就绪后再显示，避免启动黑屏等待。
  surface_config.initially_visible = false;
  auto surface = std::make_shared<DesktopVideoSurface>(std::move(surface_config));
  if (!surface->create().ok()) {
    std::cerr << "无法创建预览窗口。\n";
    return 1;
  }

  auto audio_output = std::make_shared<DesktopAudioOutput>();
  Status attached = editor.attach_surface(surface, audio_output);
  if (!attached.ok() && attached.error() == ErrorCode::audio_failed) {
    std::cerr << "[音频告警] 无法打开默认 macOS 音频设备，降级为静音视频预览。\n";
    attached = editor.attach_surface(surface, nullptr);
  }
  if (!attached.ok()) {
    std::cerr << "无法创建播放器，素材可能已损坏或使用了不支持的编码。\n";
    surface->close();
    return 5;
  }
  std::cout << "[渲染] 后端: "
            << (surface->using_metal()
                    ? "Metal GPU (零回读 CAMetalLayer)"
                    : (editor.using_gpu_renderer() ? "Metal 离屏 GPU + CPU 回读呈现"
                                                   : "CPU 兜底"))
            << " | 播放帧率: " << editor.fps().num << "/" << editor.fps().den << " fps\n";

  YACutPlayer& player = editor.player();
  const std::chrono::nanoseconds total_duration = editor.duration();
  ScrubController scrub_controller(player, total_duration);
  PreviewActionController actions(editor, player, options.fps, prepared->export_stem);

  surface->set_overlay_provider([&scrub_controller] {
    return yacut::preview_common::format_timecode(scrub_controller.display_position());
  });

  surface->set_progress_provider([&scrub_controller, total_duration] {
    ProgressOverlay overlay;
    const std::chrono::nanoseconds pos = scrub_controller.display_position();
    if (total_duration.count() > 0) {
      overlay.fraction = std::clamp(
          static_cast<double>(pos.count()) / static_cast<double>(total_duration.count()), 0.0, 1.0);
    }
    overlay.label = yacut::preview_common::format_progress_label(
        pos, total_duration, scrub_controller.last_seek_us());
    return overlay;
  });

  surface->set_scrub_callback([&scrub_controller](ScrubPhase phase, double fraction) {
    scrub_controller.on_scrub(to_common_phase(phase), fraction);
  });

  auto clear_surface_callbacks = [&surface]() {
    surface->set_key_callback({});
    surface->set_scrub_callback({});
    surface->set_overlay_provider({});
    surface->set_progress_provider({});
  };

  // 同步预呈首帧（完成解码器、字体、.yafx 着色器与 MetalLayerPresenter 冷初始化）后再展示窗口并开播。
  static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));
  surface->show();

  if (!player.play().ok()) {
    std::cerr << "无法开始播放。\n";
    clear_surface_callbacks();
    scrub_controller.stop();
    editor.detach_surface();
    surface->close();
    return 5;
  }

  surface->set_key_callback(
      [&actions](DesktopKey key) { actions.handle(translate_desktop_key(key)); });
  yacut::preview_common::print_usage_controls();

  const int window_result = surface->run_message_loop();
  clear_surface_callbacks();
  scrub_controller.stop();
  const yacut::core::TransportSnapshot snapshot = player.snapshot();
  const std::uint64_t presented = surface->presented();
  actions.shutdown_export();

  const Status released = editor.detach_surface();
  std::cout << "预览统计：呈现 " << presented << " 帧，画布 " << editor.canvas_width() << "x"
            << editor.canvas_height() << "，关闭时播放头 "
            << std::chrono::duration_cast<std::chrono::milliseconds>(snapshot.playhead).count()
            << "ms，播放器释放" << (released.ok() ? "已排空" : "失败") << "。\n";
  if (!released.ok()) {
    std::cerr << "播放器释放失败。\n";
    return 1;
  }
  return window_result == -1 ? 1 : window_result;
}

}  // namespace

int main(int argc, char** argv) try {
  std::vector<std::string> args;
  args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0U);
  for (int i = 1; i < argc; ++i) {
    args.emplace_back(argv[i]);
  }
  const std::optional<PreviewOptions> options = yacut::preview_common::parse_options_args(args);
  if (!options) {
    std::cerr << "用法：yacut_macos_preview <素材路径|草稿.json> [--fps <n>] [--size <宽x高>] "
                 "[--cpu]\n";
    return 2;
  }
  return run_editor(*options);
} catch (...) {
  return 1;
}
