// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 跨平台桌面预览公共宿主逻辑（Windows / macOS 复用）：
// 包含 ScrubController、ConsoleMetricsSink、草稿/媒体加载、时间码格式化、播控与后台 MP4 导出。
// 零 OS SDK 依赖；各端 main.cpp 仅负责窗口创建、键码映射与平台消息循环。

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/player.hpp"

namespace yacut::preview_common {

enum class ScrubPhaseKind : std::uint8_t {
  begin,
  move,
  end,
};

enum class PreviewAction : std::uint8_t {
  toggle_play_pause,
  seek_start,
  stop_and_rewind,
  export_mp4,
  toggle_mute,
  seek_back_1s,
  seek_forward_1s,
  dump_plan,
};

struct PreviewOptions {
  std::uint32_t fps = 30;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool prefer_gpu = true;
  bool enable_hdr = false;
  std::filesystem::path input_path;
};

inline std::string utf8_path(const std::filesystem::path& path) {
  const std::u8string encoded = path.u8string();
  return std::string(encoded.begin(), encoded.end());
}

inline std::optional<std::pair<std::uint32_t, std::uint32_t>> parse_size(std::string_view value) {
  const std::size_t separator = value.find('x');
  if (separator == std::string_view::npos || separator == 0 || separator + 1 == value.size()) {
    return std::nullopt;
  }
  try {
    const unsigned long width = std::stoul(std::string(value.substr(0, separator)));
    const unsigned long height = std::stoul(std::string(value.substr(separator + 1)));
    if (width == 0 || height == 0 || width > 8192 || height > 8192) {
      return std::nullopt;
    }
    return std::pair<std::uint32_t, std::uint32_t>{static_cast<std::uint32_t>(width),
                                                   static_cast<std::uint32_t>(height)};
  } catch (...) {
    return std::nullopt;
  }
}

inline std::optional<PreviewOptions> parse_options_args(const std::vector<std::string>& args) {
  PreviewOptions options;
  for (std::size_t index = 0; index < args.size(); ++index) {
    const std::string_view argument = args[index];
    if (argument == "--fps" && index + 1 < args.size()) {
      try {
        const unsigned long fps = std::stoul(args[++index]);
        if (fps == 0 || fps > 240) {
          return std::nullopt;
        }
        options.fps = static_cast<std::uint32_t>(fps);
      } catch (...) {
        return std::nullopt;
      }
      continue;
    }
    if (argument == "--size" && index + 1 < args.size()) {
      const auto size = parse_size(args[++index]);
      if (!size) {
        return std::nullopt;
      }
      options.width = size->first;
      options.height = size->second;
      continue;
    }
    if (argument == "--cpu") {
      options.prefer_gpu = false;
      continue;
    }
    if (argument == "--hdr") {
      options.enable_hdr = true;
      continue;
    }
    if (!argument.empty() && argument.front() != '-' && options.input_path.empty()) {
      const std::u8string u8(argument.begin(), argument.end());
      options.input_path = std::filesystem::path(u8);
      continue;
    }
    return std::nullopt;
  }
  if (!options.input_path.empty()) {
    return options;
  }
  return std::nullopt;
}

// UI 侧 Scrub 适配器：把鼠标拖动事件映射到 YACutPlayer::begin_scrub / scrub_to / end_scrub。
// 异步合并与 ScrubPlanner 调度全部由播放器驱动线程承担，UI 侧仅保存业务策略（松手是否恢复播放）。
class ScrubController {
 public:
  ScrubController(editor::YACutPlayer& player, std::chrono::nanoseconds duration)
      : player_(player), duration_(duration) {}

  void stop() {
    if (dragging_flag_.exchange(false, std::memory_order_relaxed)) {
      static_cast<void>(player_.end_scrub());
    }
  }

  void on_scrub(ScrubPhaseKind phase, double fraction) {
    const double clamped = std::clamp(fraction, 0.0, 1.0);
    const auto target_ns = static_cast<std::int64_t>(
        std::llround(static_cast<double>(duration_.count()) * clamped));
    const std::chrono::nanoseconds target = std::clamp(
        std::chrono::nanoseconds{target_ns}, std::chrono::nanoseconds::zero(), duration_);
    preview_target_ns_.store(target.count(), std::memory_order_relaxed);

    if (phase == ScrubPhaseKind::begin) {
      if (!dragging_flag_.exchange(true, std::memory_order_relaxed)) {
        was_playing_ = (player_.snapshot().state == core::TransportState::playing);
        static_cast<void>(player_.begin_scrub());
      }
      static_cast<void>(player_.scrub_to(target));
    } else if (phase == ScrubPhaseKind::move) {
      static_cast<void>(player_.scrub_to(target));
    } else {
      dragging_flag_.store(false, std::memory_order_relaxed);
      const auto started = std::chrono::steady_clock::now();
      static_cast<void>(player_.end_scrub(target));
      const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - started)
                                  .count();
      last_seek_us_.store(elapsed_us, std::memory_order_relaxed);
      const bool resume = std::exchange(was_playing_, false);
      if (resume) {
        static_cast<void>(player_.play());
      }
    }
  }

  bool is_dragging() const noexcept { return dragging_flag_.load(std::memory_order_relaxed); }

  std::chrono::nanoseconds preview_target() const noexcept {
    return std::chrono::nanoseconds{preview_target_ns_.load(std::memory_order_relaxed)};
  }

  std::int64_t last_seek_us() const noexcept {
    return last_seek_us_.load(std::memory_order_relaxed);
  }

  std::chrono::nanoseconds display_position() const {
    return is_dragging() ? preview_target() : player_.snapshot().playhead;
  }

 private:
  editor::YACutPlayer& player_;
  std::chrono::nanoseconds duration_{0};
  bool was_playing_ = false;
  std::atomic<bool> dragging_flag_{false};
  std::atomic<std::int64_t> preview_target_ns_{0};
  std::atomic<std::int64_t> last_seek_us_{-1};
};

// ---- 按节点耗时采集（每秒窗口聚合） ----

struct PhaseBucket {
  std::vector<std::int64_t> samples;  // nanoseconds

  void clear() { samples.clear(); }
  void add(std::int64_t ns) { samples.push_back(ns); }

  std::tuple<std::int64_t, std::int64_t, std::int64_t> quantiles_ns() const {
    if (samples.empty()) return {0, 0, 0};
    std::vector<std::int64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    auto pick = [&](double p) -> std::int64_t {
      if (sorted.size() == 1) return sorted[0];
      const double idx = p * static_cast<double>(sorted.size() - 1);
      const std::size_t lo = static_cast<std::size_t>(idx);
      const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
      const double frac = idx - static_cast<double>(lo);
      return static_cast<std::int64_t>(static_cast<double>(sorted[lo]) * (1.0 - frac) +
                                       static_cast<double>(sorted[hi]) * frac);
    };
    std::int64_t sum = 0;
    for (auto v : sorted) sum += v;
    return {pick(0.5), pick(0.95), sum / static_cast<std::int64_t>(sorted.size())};
  }

  std::size_t count() const { return samples.size(); }
  bool empty() const { return samples.empty(); }
};

class ConsoleMetricsSink final : public core::MetricsSink {
 public:
  void on_phase(const core::PhaseSample& sample) override {
    const std::lock_guard<std::mutex> lock(mu_);
    auto& bucket = current_[std::string(sample.node)][phase_key(sample.phase)];
    bucket.add(sample.duration.count());
    if (!next_flush_.has_value()) {
      next_flush_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    } else if (std::chrono::steady_clock::now() >= *next_flush_) {
      flush_locked();
      next_flush_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    }
  }

  void flush() {
    const std::lock_guard<std::mutex> lock(mu_);
    flush_locked();
  }

 private:
  static const char* phase_key(core::WaitPhase p) noexcept {
    switch (p) {
      case core::WaitPhase::wall:
        return "wall";
      case core::WaitPhase::upstream:
        return "upstream";
      case core::WaitPhase::present:
        return "present";
      case core::WaitPhase::admit:
        return "admit";
    }
    return "?";
  }

  static std::string phase_label(const char* key) {
    if (std::string_view(key) == "wall") return "wall  (含上游等待)";
    if (std::string_view(key) == "upstream") return "upstream (等上游)";
    if (std::string_view(key) == "present") return "present (等上屏)";
    return std::string(key);
  }

  static double ns_to_ms(std::int64_t ns) noexcept {
    return static_cast<double>(ns) / 1'000'000.0;
  }

  void flush_locked() {
    if (current_.empty()) return;
    std::cout << "\n=== 节点耗时 (最近 1s 窗口) ===\n";
    std::vector<std::string> node_names;
    node_names.reserve(current_.size());
    for (const auto& kv : current_) node_names.push_back(kv.first);
    std::sort(node_names.begin(), node_names.end());

    for (const auto& node_name : node_names) {
      const auto& phases = current_[node_name];
      PhaseBucket exclusive;
      if (auto wit = phases.find("wall"); wit != phases.end()) {
        exclusive.samples.reserve(wit->second.samples.size());
        if (auto up = phases.find("upstream"); up != phases.end()) {
          auto [w_p50, w_p95, w_avg] = wit->second.quantiles_ns();
          auto [u_p50, u_p95, u_avg] = up->second.quantiles_ns();
          exclusive.add(std::max<std::int64_t>(0, w_avg - u_avg));
          exclusive.add(std::max<std::int64_t>(0, w_p50 - u_p50));
          exclusive.add(std::max<std::int64_t>(0, w_p95 - u_p95));
        } else {
          exclusive = wit->second;
        }
      }

      std::cout << "[" << node_name << "]\n";
      for (const auto& pk : {"wall", "upstream", "present"}) {
        auto it = phases.find(pk);
        if (it == phases.end() || it->second.empty()) continue;
        auto [p50, p95, avg] = it->second.quantiles_ns();
        std::cout << "  " << phase_label(pk) << " | n=" << it->second.count()
                  << " | p50=" << ns_to_ms(p50) << "ms"
                  << "  p95=" << ns_to_ms(p95) << "ms"
                  << "  avg=" << ns_to_ms(avg) << "ms\n";
      }
      if (!exclusive.empty()) {
        auto [p50, p95, avg] = exclusive.quantiles_ns();
        std::cout << "  EXCLUSIVE       | (wall - upstream 近似)"
                  << " | p50≈" << ns_to_ms(p50) << "ms"
                  << "  p95≈" << ns_to_ms(p95) << "ms"
                  << "  avg≈" << ns_to_ms(avg) << "ms\n";
      }
    }
    current_.clear();
    std::cout << "================================\n\n";
  }

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::unordered_map<std::string, PhaseBucket>> current_;
  std::optional<std::chrono::steady_clock::time_point> next_flush_;
};

// 桌面宿主：只校验文件或裸特效目录可打开；容器探测与解码由编辑器内部完成。
class DesktopAssetOpener final : public draft::AssetOpener {
 public:
  core::Status open(std::string_view, std::string_view path) override {
    const std::string text(path);
    const std::u8string encoded(text.begin(), text.end());
    const std::filesystem::path fs_path(encoded);
    std::error_code error;
    if (std::filesystem::is_regular_file(fs_path, error) && !error) {
      return {};
    }
    error.clear();
    if (std::filesystem::is_directory(fs_path, error) && !error) {
      std::error_code mec;
      const bool has_manifest =
          (std::filesystem::is_regular_file(fs_path / "manifest.json", mec) && !mec) ||
          (std::filesystem::is_regular_file(fs_path / "package.json", mec) && !mec);
      if (has_manifest) {
        return {};
      }
    }
    return core::ErrorCode::container_open_failed;
  }
};

inline std::string pad_number(std::int64_t value, std::size_t width) {
  std::string text = std::to_string(value);
  if (text.size() < width) {
    text.insert(0, width - text.size(), '0');
  }
  return text;
}

// 毫秒读秒器：mm:ss.mmm，超过一小时显示 hh:mm:ss.mmm。
inline std::string format_timecode(std::chrono::nanoseconds position) {
  const std::int64_t total_ms = std::max<std::int64_t>(
      0, std::chrono::duration_cast<std::chrono::milliseconds>(position).count());
  const std::int64_t hours = total_ms / 3'600'000;
  const std::int64_t minutes = (total_ms / 60'000) % 60;
  const std::int64_t seconds = (total_ms / 1'000) % 60;
  const std::int64_t millis = total_ms % 1'000;
  std::string text;
  if (hours > 0) {
    text = pad_number(hours, 2) + ":";
  }
  return text + pad_number(minutes, 2) + ":" + pad_number(seconds, 2) + "." +
         pad_number(millis, 3);
}

inline std::string format_progress_label(std::chrono::nanoseconds pos,
                                         std::chrono::nanoseconds total_duration,
                                         std::int64_t last_seek_us) {
  std::string label = format_timecode(pos) + " / " + format_timecode(total_duration);
  if (last_seek_us >= 0) {
    std::ostringstream oss;
    oss << "  |  seek " << std::fixed << std::setprecision(1)
        << (static_cast<double>(last_seek_us) / 1000.0) << "ms";
    label += oss.str();
  }
  return label;
}

inline std::string media_draft(const std::string& file, std::uint32_t width, std::uint32_t height,
                               std::chrono::nanoseconds duration) {
  const auto end_ms = std::max<std::int64_t>(
      1, std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
  return std::string(R"json({"version":2,"canvas":{"width":)json") + std::to_string(width) +
         R"json(,"height":)json" + std::to_string(height) +
         R"json(},"assets":{"a":{"path":")json" + file +
         R"json("}},"tracks":[{"id":"t1","kind":"video","clips":[{"id":"c1","type":"video",)json"
         R"json("asset":"a","timeline":{"start":0,"end":)json" +
         std::to_string(end_ms) + R"json(},"source":{"in":0}}]}]})json";
}

inline bool has_json_suffix(const std::filesystem::path& path) {
  std::string ext = utf8_path(path.extension());
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return ext == ".json";
}

inline std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

inline std::string resolve_resource_root(const std::filesystem::path& file_path) {
  const std::filesystem::path parent = file_path.parent_path();
  return parent.empty() ? std::string(".") : utf8_path(parent);
}

struct PreparedDraft {
  std::string draft_json;
  std::string resource_root;
  std::filesystem::path export_stem;
  std::filesystem::path display_name;
};

inline std::optional<PreparedDraft> prepare_draft(const PreviewOptions& options) {
  PreparedDraft out;
  out.display_name = options.input_path.filename();
  out.export_stem = options.input_path.stem();
  if (out.export_stem.empty()) {
    out.export_stem = std::filesystem::path("yacut");
  }
  out.resource_root = resolve_resource_root(options.input_path);

  if (has_json_suffix(options.input_path)) {
    out.draft_json = read_text_file(options.input_path);
    if (out.draft_json.empty()) {
      std::cerr << "无法读取草稿文件。\n";
      return std::nullopt;
    }
    return out;
  }

  const std::string media = utf8_path(options.input_path);
  const core::Expected<editor::MediaProbe> probe = editor::probe_media(media);
  if (!probe) {
    std::cerr << "无法打开素材文件，请检查路径和容器格式。\n";
    return std::nullopt;
  }
  const editor::MediaProbe& info = probe.value();
  const std::uint32_t width = options.width == 0 ? info.width : options.width;
  const std::uint32_t height = options.height == 0 ? info.height : options.height;
  // 容器未声明时长时给一个可播放的兜底，避免生成零长片段。
  const std::chrono::nanoseconds duration =
      info.duration > std::chrono::nanoseconds::zero() ? info.duration : std::chrono::seconds(10);
  out.draft_json = media_draft(utf8_path(out.display_name), width, height, duration);
  return out;
}

// 统一的播控与后台 MP4 导出控制器（Windows / macOS 共用）。
class PreviewActionController {
 public:
  PreviewActionController(editor::YACutEditor& editor, editor::YACutPlayer& player,
                          std::uint32_t fps, std::filesystem::path export_stem)
      : editor_(editor),
        player_(player),
        fps_(fps),
        export_stem_(std::move(export_stem)) {}

  void handle(PreviewAction action) {
    constexpr std::chrono::seconds kSeekStep{1};
    switch (action) {
      case PreviewAction::toggle_play_pause:
        if (player_.snapshot().state == core::TransportState::playing) {
          static_cast<void>(player_.pause());
        } else {
          static_cast<void>(player_.play());
        }
        break;
      case PreviewAction::seek_start:
        static_cast<void>(player_.seek(std::chrono::nanoseconds::zero()));
        break;
      case PreviewAction::stop_and_rewind:
        static_cast<void>(player_.stop());
        static_cast<void>(player_.seek(std::chrono::nanoseconds::zero()));
        break;
      case PreviewAction::export_mp4:
        trigger_background_export();
        break;
      case PreviewAction::toggle_mute:
        muted_ = !muted_;
        player_.set_mute(muted_);
        std::cout << (muted_ ? "[音频] 已静音\n" : "[音频] 取消静音\n");
        break;
      case PreviewAction::seek_back_1s:
        static_cast<void>(player_.seek(std::max(std::chrono::nanoseconds::zero(),
                                                player_.snapshot().playhead - kSeekStep)));
        break;
      case PreviewAction::seek_forward_1s:
        static_cast<void>(player_.seek(
            std::min(player_.duration(), player_.snapshot().playhead + kSeekStep)));
        break;
      case PreviewAction::dump_plan:
        std::cout << "\n[PlanDump]\n" << editor_.dump_plan() << std::flush;
        break;
    }
  }

  void shutdown_export() {
    if (!export_editor_) {
      return;
    }
    if (export_editor_->exporter().running()) {
      std::cout << "[导出] 窗口已关闭，正在取消并等待后台导出安全结束...\n" << std::flush;
      static_cast<void>(export_editor_->exporter().cancel());
    }
    static_cast<void>(export_editor_->exporter().wait());
    export_editor_.reset();
  }

 private:
  void trigger_background_export() {
    if (export_editor_ && export_editor_->exporter().running()) {
      const editor::ExportSnapshot running_snap = export_editor_->exporter().snapshot();
      std::ostringstream oss;
      oss << "[导出] 正在后台导出中（" << std::fixed << std::setprecision(1)
          << (running_snap.progress * 100.0) << "%），请等待完成后再触发。\n";
      std::cout << oss.str() << std::flush;
      return;
    }
    if (export_editor_) {
      static_cast<void>(export_editor_->exporter().wait());
      export_editor_.reset();
    }

    std::error_code fs_ec;
    const std::filesystem::path export_dir = std::filesystem::current_path(fs_ec) / "exports";
    std::filesystem::create_directories(export_dir, fs_ec);
    if (fs_ec) {
      std::cerr << "[导出] 无法创建导出目录 exports/：" << fs_ec.message() << "\n";
      return;
    }
    std::filesystem::path out_file = export_stem_;
    out_file += "_export.mp4";
    const std::filesystem::path out_path =
        std::filesystem::absolute(export_dir / out_file, fs_ec);
    const std::string out_path_utf8 = utf8_path(out_path);

    core::Expected<std::unique_ptr<editor::YACutEditor>> cloned = editor_.clone();
    if (!cloned) {
      std::cerr << "[导出] 克隆编辑器失败（错误码 " << static_cast<int>(cloned.error())
                << "）。\n";
      return;
    }

    editor::ExportConfig export_cfg{};
    export_cfg.output_path = out_path_utf8;
    export_cfg.container.format = "mp4";
    export_cfg.container.fast_start = true;
    export_cfg.video.fps = core::RationalFps{fps_, 1};

    const core::Status attach_exp = cloned.value()->attach_exporter(export_cfg);
    if (!attach_exp.ok()) {
      std::cerr << "[导出] 初始化导出器失败（错误码 " << static_cast<int>(attach_exp.error())
                << "）。\n";
      return;
    }

    export_editor_ = std::move(cloned.value());
    const auto started_at = std::chrono::steady_clock::now();
    auto last_printed_percent = std::make_shared<int>(-1);

    {
      std::ostringstream oss;
      oss << "[导出] 开始后台导出（不影响预览播放）-> " << out_path_utf8 << "\n";
      std::cout << oss.str() << std::flush;
    }

    const core::Status start_exp = export_editor_->exporter().start(
        [out_path_utf8, started_at,
         last_printed_percent](const editor::ExportSnapshot& exp_snap) {
          const double pct_exact = std::clamp(exp_snap.progress * 100.0, 0.0, 100.0);
          const int pct_int = static_cast<int>(pct_exact + 0.5);
          if (exp_snap.state == editor::ExportState::running) {
            if (*last_printed_percent < 0 || pct_int >= *last_printed_percent + 5 ||
                pct_int >= 100) {
              *last_printed_percent = pct_int;
              const auto pts_ms =
                  std::chrono::duration_cast<std::chrono::milliseconds>(exp_snap.exported_pts)
                      .count();
              const auto dur_ms =
                  std::chrono::duration_cast<std::chrono::milliseconds>(exp_snap.export_duration)
                      .count();
              std::ostringstream oss;
              oss << "[导出] 进度 " << std::fixed << std::setprecision(1) << pct_exact << "% ("
                  << exp_snap.committed_frames << "/" << exp_snap.total_frames << " 帧, "
                  << pts_ms << "ms / " << dur_ms << "ms)\n";
              std::cout << oss.str() << std::flush;
            }
          } else if (exp_snap.state == editor::ExportState::completed) {
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - started_at)
                                        .count();
            const double size_mb =
                static_cast<double>(exp_snap.bytes_written) / (1024.0 * 1024.0);
            std::ostringstream oss;
            oss << "[导出] 完成 " << std::fixed << std::setprecision(1) << pct_exact << "% ("
                << exp_snap.committed_frames << "/" << exp_snap.total_frames << " 帧, 耗时 "
                << elapsed_ms << "ms, 编码器 " << exp_snap.active_video_backend << ", 大小 "
                << std::setprecision(2) << size_mb << " MB)\n"
                << "[导出] 输出文件：" << out_path_utf8 << "\n";
            std::cout << oss.str() << std::flush;
          } else if (exp_snap.state == editor::ExportState::cancelled) {
            std::cout << "[导出] 已取消。\n" << std::flush;
          } else if (exp_snap.state == editor::ExportState::failed) {
            std::ostringstream oss;
            oss << "[导出] 失败（错误码 " << static_cast<int>(exp_snap.error.error()) << "）。\n";
            std::cerr << oss.str() << std::flush;
          }
        });
    if (!start_exp.ok()) {
      std::cerr << "[导出] 启动失败（错误码 " << static_cast<int>(start_exp.error()) << "）。\n";
      export_editor_.reset();
    }
  }

  editor::YACutEditor& editor_;
  editor::YACutPlayer& player_;
  std::uint32_t fps_ = 30;
  std::filesystem::path export_stem_;
  bool muted_ = false;
  std::unique_ptr<editor::YACutEditor> export_editor_;
};

inline void print_usage_controls() {
  std::cout << "操作说明：底部进度条可点击/拖拽 Scrub；Space 播放/暂停，S 停止并回到开头，R "
               "回到开头，E 导出 MP4，M 静音开关，←/→ 后退/前进 1s。\n";
}

}  // namespace yacut::preview_common
