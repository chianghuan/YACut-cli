// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

// Windows 桌面播放测试：草稿或素材 → 编辑器 → Win32 窗口。
// 公共播控、Scrub、指标聚合与后台 MP4 导出见 apps/preview_common/preview_host.hpp。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "preview_common/preview_host.hpp"
#include "yacut/platform/windows/wasapi_audio_output.hpp"
#include "yacut/platform/windows/win32_surface.hpp"
#include "yacut/platform/windows/windows_backends.hpp"

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::Metrics;
using yacut::core::Status;
using yacut::editor::EditorConfig;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::platform::windows::DesktopAudioOutput;
using yacut::platform::windows::DesktopSurfaceConfig;
using yacut::platform::windows::DesktopVideoSurface;
using yacut::platform::windows::ProgressOverlay;
using yacut::platform::windows::ScrubPhase;
using yacut::preview_common::ConsoleMetricsSink;
using yacut::preview_common::DesktopAssetOpener;
using yacut::preview_common::PreparedDraft;
using yacut::preview_common::PreviewAction;
using yacut::preview_common::PreviewActionController;
using yacut::preview_common::PreviewOptions;
using yacut::preview_common::ScrubController;
using yacut::preview_common::ScrubPhaseKind;

std::wstring ascii_to_wstring(const std::string& text) {
  return std::wstring(text.begin(), text.end());
}

std::string wide_arg_to_utf8(const wchar_t* arg) {
  if (arg == nullptr) {
    return {};
  }
  const int needed = WideCharToMultiByte(CP_UTF8, 0, arg, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, arg, -1, out.data(), needed, nullptr, nullptr);
  return out;
}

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

std::optional<PreviewAction> translate_vk(std::uint32_t key) noexcept {
  switch (key) {
    case VK_SPACE:
      return PreviewAction::toggle_play_pause;
    case 'R':
      return PreviewAction::seek_start;
    case 'S':
      return PreviewAction::stop_and_rewind;
    case 'E':
      return PreviewAction::export_mp4;
    case 'D':
      return PreviewAction::dump_plan;
    case 'M':
      return PreviewAction::toggle_mute;
    case VK_LEFT:
      return PreviewAction::seek_back_1s;
    case VK_RIGHT:
      return PreviewAction::seek_forward_1s;
    default:
      return std::nullopt;
  }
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
  // 注册 Windows 平台原生能力（WIC 静态图片解码器等）；不支持的格式自动回落 FFmpeg 软解。
  static_cast<void>(yacut::platform::windows::register_windows_backends(editor.backends()));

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

  const std::wstring title = L"YACut 桌面预览 - " + prepared->display_name.wstring();
  DesktopSurfaceConfig surface_config;
  surface_config.width = editor.canvas_width();
  surface_config.height = editor.canvas_height();
  surface_config.title = title;
  surface_config.prefer_vulkan = options.prefer_gpu;
  // 先隐藏建窗，待 Vulkan 离屏渲染器、SwapChain 与首帧就绪后再显示，避免启动黑屏等待。
  surface_config.initially_visible = false;
  auto surface = std::make_shared<DesktopVideoSurface>(std::move(surface_config));
  if (!surface->create().ok()) {
    std::cerr << "无法创建预览窗口。\n";
    return 1;
  }

  auto audio_output = std::make_shared<DesktopAudioOutput>();
  Status attached = editor.attach_surface(surface, audio_output);
  if (!attached.ok() && attached.error() == ErrorCode::audio_failed) {
    std::cerr << "[音频告警] 无法打开默认 Windows 音频设备，降级为静音视频预览。\n";
    attached = editor.attach_surface(surface, nullptr);
  }
  if (!attached.ok()) {
    std::cerr << "无法创建播放器，素材可能已损坏或使用了不支持的编码。\n";
    surface->close();
    return 5;
  }
  std::cout << "[渲染] 后端: "
            << (surface->using_vulkan()
                    ? "Vulkan GPU (零回读 SwapChain + 显示器色彩管理)"
                    : (editor.using_gpu_renderer() ? "Vulkan 离屏 GPU + GDI 回读呈现"
                                                   : "CPU (GDI 兜底)"))
            << " | 播放帧率: " << editor.fps().num << "/" << editor.fps().den << " fps\n";

  YACutPlayer& player = editor.player();
  const std::chrono::nanoseconds total_duration = editor.duration();
  ScrubController scrub_controller(player, total_duration);
  PreviewActionController actions(editor, player, options.fps, prepared->export_stem);

  surface->set_overlay_provider([&scrub_controller] {
    return ascii_to_wstring(
        yacut::preview_common::format_timecode(scrub_controller.display_position()));
  });

  surface->set_progress_provider([&scrub_controller, total_duration] {
    ProgressOverlay overlay;
    const std::chrono::nanoseconds pos = scrub_controller.display_position();
    if (total_duration.count() > 0) {
      overlay.fraction = std::clamp(
          static_cast<double>(pos.count()) / static_cast<double>(total_duration.count()), 0.0, 1.0);
    }
    overlay.label = ascii_to_wstring(yacut::preview_common::format_progress_label(
        pos, total_duration, scrub_controller.last_seek_us()));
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

  // 同步预呈首帧后再显示窗口并开播，消除启动黑屏期。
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

  surface->set_key_callback([&actions](std::uint32_t key) {
    if (const std::optional<PreviewAction> action = translate_vk(key); action.has_value()) {
      actions.handle(*action);
    }
  });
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

int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  std::vector<std::string> args;
  args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0U);
  for (int i = 1; i < argc; ++i) {
    args.push_back(wide_arg_to_utf8(argv[i]));
  }
  const std::optional<PreviewOptions> options = yacut::preview_common::parse_options_args(args);
  if (!options) {
    std::cerr << "用法：yacut_windows_preview <素材路径|草稿.json> [--fps <n>] [--size <宽x高>] "
                 "[--cpu]\n";
    return 2;
  }
  return run_editor(*options);
}
