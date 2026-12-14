// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/editor.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"
#include "yacut/editor/editor_runtime.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/editor/player_graph.hpp"
#include "yacut/hal/renderer.hpp"
#include "yacut/hal/surface.hpp"
#include "yacut/platform/common/cpu_renderer.hpp"

namespace yacut::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::SourceId;
using core::Status;

// 把宿主打开器包一层：草稿层只需要 SourceId，编辑器还需要 SourceId -> 路径，
// 供轨道工厂创建各自独占的读取源。
class PathRecordingOpener final : public draft::AssetOpener {
 public:
  explicit PathRecordingOpener(draft::AssetOpener& host) : host_(host) {}

  Expected<SourceId> open(std::string_view asset_id, std::string_view path) override {
    Expected<SourceId> opened = host_.open(asset_id, path);
    if (!opened) {
      return opened.error();
    }
    sources_[opened.value()] = SourceEntry{std::string(path)};
    return opened;
  }

  SourceTable take_sources() { return std::move(sources_); }

 private:
  draft::AssetOpener& host_;
  SourceTable sources_;
};

}  // namespace

YACutEditor::YACutEditor(EditorConfig config)
    : config_(std::move(config)),
      runtime_(std::make_shared<EditorRuntime>()),
      player_(std::unique_ptr<YACutPlayer>(new YACutPlayer())),
      exporter_(std::unique_ptr<YACutExporter>(new YACutExporter())),
      grabber_(std::unique_ptr<YACutGrabber>(new YACutGrabber())) {
  runtime_->decode_session_soft_limit = config_.decode_session_soft_limit;
}

Expected<std::unique_ptr<YACutEditor>> YACutEditor::create(EditorConfig config) {
  if (config.asset_opener == nullptr) {
    return ErrorCode::invalid_argument;
  }
  auto editor = std::unique_ptr<YACutEditor>(new YACutEditor(std::move(config)));
  return editor;
}

YACutEditor::~YACutEditor() { static_cast<void>(release_resources()); }

Expected<std::unique_ptr<YACutEditor>> YACutEditor::clone() const {
  auto copy = std::unique_ptr<YACutEditor>(new YACutEditor(config_));
  copy->content_ = content_;
  copy->warnings_ = warnings_;
  copy->track_order_ = track_order_;
  copy->loaded_ = loaded_;
  copy->runtime_->metrics = runtime_->metrics;
  copy->runtime_->decode_session_soft_limit = runtime_->decode_session_soft_limit;
  runtime_->backends.copy_to(copy->runtime_->backends);
  if (core::EffectParamsVersion::Snapshot snap = runtime_->params.acquire()) {
    auto cloned_params = std::make_shared<core::EffectParams>(*snap);
    copy->runtime_->params.publish(std::move(cloned_params));
  }
  return copy;
}

Status YACutEditor::load(std::string_view json) {
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }

  draft::PathResolver paths(config_.resource_root);
  PathRecordingOpener opener(*config_.asset_opener);
  Expected<draft::LoadResult> loaded = draft::load_draft(json, paths, opener);
  if (!loaded) {
    // 结构错误：此前加载的画布、时间线与参数一律保持原状。
    return loaded.error();
  }

  draft::LoadResult& result = loaded.value();
  PlayerContent next;
  next.timeline = std::move(result.timeline);
  next.sources = opener.take_sources();
  next.track_kinds.reserve(result.track_kinds.size());
  for (const auto& [track, kind] : result.track_kinds) {
    next.track_kinds.emplace(track, kind == draft::TrackKind::audio ? TrackKind::audio
                                                                    : TrackKind::video);
  }
  next.canvas_width = result.canvas_width;
  next.canvas_height = result.canvas_height;
  next.duration = next.timeline.duration();

  // 播放中不接受新内容；rebuild 自身也会拒绝并保持旧图。
  if (target_ == EditorTarget::player) {
    if (const Status rebuilt = player_->rebuild(next); !rebuilt.ok()) {
      return rebuilt;
    }
  } else if (shared_graph_) {
    // 处于空闲或已停导出态但保留了热图：增量编译更新共享图。
    if (!shared_graph_->compile(next).ok()) {
      return ErrorCode::invalid_argument;
    }
  }

  content_ = std::move(next);
  track_order_ = std::move(result.track_order);
  warnings_ = std::move(result.warnings);
  loaded_ = true;

  auto params = std::make_shared<core::EffectParams>(std::move(result.effect_params));
  runtime_->params.publish(std::move(params));
  if (target_ == EditorTarget::grabber) {
    grabber_->update_content(content_);
  }
  return {};
}

core::EffectParamsVersion& YACutEditor::effect_params() noexcept { return runtime_->params; }

const core::EffectParamsVersion& YACutEditor::effect_params() const noexcept {
  return runtime_->params;
}

void YACutEditor::set_metrics(core::Metrics* metrics) noexcept {
  runtime_->metrics = metrics;
}

core::BackendRegistry& YACutEditor::backends() noexcept { return runtime_->backends; }

const core::BackendRegistry& YACutEditor::backends() const noexcept {
  return runtime_->backends;
}

bool YACutEditor::using_gpu_renderer() const noexcept {
  return renderer_ != nullptr && renderer_->color_convert_renderer() != nullptr;
}

void YACutEditor::ensure_renderer() {
  if (renderer_) {
    return;
  }
  auto try_create = [this](std::string_view name) -> std::shared_ptr<hal::IRenderer> {
    Expected<std::unique_ptr<core::Backend>> created =
        runtime_->backends.create(core::BackendKind::renderer, name);
    if (!created || !created.value()) {
      return nullptr;
    }
    auto* backend = dynamic_cast<hal::RendererBackend*>(created.value().get());
    if (backend == nullptr) {
      return nullptr;
    }
    return backend->take_renderer();
  };

  if (!config_.preferred_renderer.empty()) {
    renderer_ = try_create(config_.preferred_renderer);
  }
  if (!renderer_ && config_.prefer_gpu) {
    for (const core::BackendInfo& info :
         runtime_->backends.available(core::BackendKind::renderer)) {
      if (!config_.preferred_renderer.empty() && info.name == config_.preferred_renderer) {
        continue;
      }
      renderer_ = try_create(info.name);
      if (renderer_) {
        break;
      }
    }
  }
  if (!renderer_) {
    renderer_ = std::make_shared<platform::common::DesktopCpuRenderer>();
  }
}

Status YACutEditor::ensure_shared_graph(bool need_audio) {
  ensure_renderer();

  const bool has_audio_clips = !content_.audio_timeline().clips().empty();
  const bool want_audio = need_audio || has_audio_clips;

  if (shared_graph_ && want_audio && !shared_graph_has_audio_) {
    // 之前以无音频方式建图，但新形态需要音频图：先拆旧图释放各阶段缓存纹理，再清理渲染器纹理池。
    shared_graph_->shutdown();
    shared_graph_.reset();
    if (renderer_) {
      renderer_->reset_pools();
    }
    shared_graph_has_audio_ = false;
  }

  if (!shared_graph_) {
    shared_graph_ = std::make_shared<PlayerGraph>(*runtime_, *renderer_, nullptr, want_audio,
                                                  AudioPipelineConfig{}, renderer_);
    shared_graph_has_audio_ = want_audio;
    if (!shared_graph_->compile(content_).ok()) {
      shared_graph_->shutdown();
      shared_graph_.reset();
      shared_graph_has_audio_ = false;
      return ErrorCode::invalid_argument;
    }
  }
  return {};
}

Status YACutEditor::attach_player_impl(hal::VideoSurface& surface, hal::IAudioOutput* audio_output,
                                           std::shared_ptr<hal::VideoSurface> surface_owner,
                                           std::shared_ptr<hal::IAudioOutput> audio_output_owner,
                                           PlayerConfig config, bool restore_bookmark) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none || !config.fps.valid()) {
    return ErrorCode::invalid_argument;
  }

  runtime_->clock.set_fps(config.fps);
  surface.set_fill_mode(config.fill_mode);

  const bool need_audio = (audio_output != nullptr);
  if (const Status graph_ok = ensure_shared_graph(need_audio); !graph_ok.ok()) {
    return graph_ok;
  }

  const bool direct_gpu = surface.attach_renderer(renderer_);
  const Status activated =
      player_->activate(runtime_, surface, content_, shared_graph_, audio_output,
                        std::move(surface_owner), std::move(audio_output_owner),
                        config_.drain_timeout, config_.refresh_timeout, direct_gpu);
  if (!activated.ok()) {
    surface.detach_renderer();
    return activated;
  }
  target_ = EditorTarget::player;

  if (restore_bookmark && has_preview_bookmark_) {
    // 即使原书签在 0ms，也必须显式 seek 复位经 Exporter/Grabber 移动过的共享源游标并刷新首帧。
    const std::chrono::nanoseconds clamped =
        std::clamp(preview_bookmark_playhead_, std::chrono::nanoseconds::zero(), content_.duration);
    static_cast<void>(player_->seek(clamped));
  }
  return {};
}

Status YACutEditor::attach_surface(hal::VideoSurface& surface, hal::IAudioOutput* audio_output,
                                       PlayerConfig config) {
  return attach_player_impl(surface, audio_output, nullptr, nullptr, config,
                            /*restore_bookmark=*/false);
}

Status YACutEditor::attach_surface(std::shared_ptr<hal::VideoSurface> surface,
                                       std::shared_ptr<hal::IAudioOutput> audio_output,
                                       PlayerConfig config) {
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  hal::VideoSurface& surface_ref = *surface;
  hal::IAudioOutput* audio_ptr = audio_output.get();
  return attach_player_impl(surface_ref, audio_ptr, std::move(surface), std::move(audio_output),
                            config, /*restore_bookmark=*/false);
}

Status YACutEditor::attach_exporter(ExportConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none) {
    return ErrorCode::invalid_argument;
  }
  if (config.video.enabled && !config.video.fps.valid()) {
    return ErrorCode::invalid_argument;
  }
  if (config.video.enabled) {
    runtime_->clock.set_fps(config.video.fps);
  }

  const bool need_audio = config.audio.enabled && !content_.audio_timeline().clips().empty();
  if (const Status graph_ok = ensure_shared_graph(need_audio); !graph_ok.ok()) {
    return graph_ok;
  }

  ++retarget_epoch_;
  const Status activated =
      exporter_->activate(runtime_, shared_graph_, content_, std::move(config), retarget_epoch_);
  if (!activated.ok()) {
    return activated;
  }
  target_ = EditorTarget::exporter;
  return {};
}

Status YACutEditor::attach_grabber(GrabberConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ != EditorTarget::none) {
    return ErrorCode::invalid_argument;
  }

  if (const Status graph_ok = ensure_shared_graph(/*need_audio=*/false); !graph_ok.ok()) {
    return graph_ok;
  }

  ++retarget_epoch_;
  const Status activated =
      grabber_->activate(runtime_, shared_graph_, content_, std::move(config), retarget_epoch_);
  if (!activated.ok()) {
    return activated;
  }
  target_ = EditorTarget::grabber;
  return {};
}

Status YACutEditor::detach_target() {
  if (target_ == EditorTarget::none) {
    return {};
  }
  if (target_ == EditorTarget::player) {
    preview_bookmark_playhead_ = player_->snapshot().playhead;
    has_preview_bookmark_ = true;
    // 热卸下：仅排空播控、卸下预览汇点并解绑 Surface 呈现资源；100% 保留热 shared_graph_ 与离屏 renderer_。
    const Status st = player_->shutdown(/*preserve_shared_graph=*/true);
    if (st.error() == ErrorCode::timeout) {
      // 在途协程转交后台收尸线程：隔离本侧共享图与渲染器句柄。
      shared_graph_.reset();
      renderer_.reset();
      shared_graph_has_audio_ = false;
    }
    target_ = EditorTarget::none;
    return st;
  }
  if (target_ == EditorTarget::grabber) {
    const Status st = grabber_->deactivate();
    if (!st.ok()) {
      return st;
    }
    target_ = EditorTarget::none;
    return {};
  }
  // EditorTarget::exporter
  const Status st = exporter_->deactivate();
  if (!st.ok()) {
    return st;
  }
  target_ = EditorTarget::none;
  return {};
}

Status YACutEditor::release_resources() {
  Status status{};
  if (target_ == EditorTarget::player) {
    status = player_->shutdown(/*preserve_shared_graph=*/false);
    target_ = EditorTarget::none;
  } else if (target_ == EditorTarget::exporter) {
    if (exporter_->running()) {
      static_cast<void>(exporter_->cancel());
    }
    status = exporter_->deactivate();
    target_ = EditorTarget::none;
  } else if (target_ == EditorTarget::grabber) {
    status = grabber_->deactivate();
    target_ = EditorTarget::none;
  }
  if (status.error() == ErrorCode::timeout) {
    // 在途协程已转交后台收尸线程：绝不在调用线程强拆共享图或重置渲染器，仅交出本侧引用。
    shared_graph_.reset();
    renderer_.reset();
    shared_graph_has_audio_ = false;
    return status;
  }
  // 先拆共享图，使图内阶段（如 ImageSourceStage 缓存）先把纹理句柄归还给存活的渲染器池，
  // 随后再清理并释放离屏渲染器。
  if (shared_graph_) {
    shared_graph_->shutdown();
    shared_graph_.reset();
  }
  if (renderer_) {
    renderer_->reset_pools();
    renderer_.reset();
  }
  shared_graph_has_audio_ = false;
  return status;
}

Status YACutEditor::detach_surface() {
  if (target_ != EditorTarget::player) {
    return {};
  }
  return release_resources();
}

Status YACutEditor::retarget_to_exporter(ExportConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_exporter(std::move(config));
}

Status YACutEditor::retarget_to_grabber(GrabberConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_grabber(std::move(config));
}

Status YACutEditor::retarget_to_player(hal::VideoSurface& surface, hal::IAudioOutput* audio_output,
                                           PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  return attach_player_impl(surface, audio_output, nullptr, nullptr, config,
                            /*restore_bookmark=*/true);
}

Status YACutEditor::retarget_to_player(std::shared_ptr<hal::VideoSurface> surface,
                                           std::shared_ptr<hal::IAudioOutput> audio_output,
                                           PlayerConfig config) {
  if (!loaded_) {
    return ErrorCode::not_ready;
  }
  if (surface == nullptr) {
    return ErrorCode::invalid_argument;
  }
  if (target_ == EditorTarget::exporter && exporter_->running()) {
    return ErrorCode::invalid_argument;
  }
  if (target_ != EditorTarget::none) {
    if (const Status detached = detach_target(); !detached.ok()) {
      return detached;
    }
  }
  hal::VideoSurface& surface_ref = *surface;
  hal::IAudioOutput* audio_ptr = audio_output.get();
  return attach_player_impl(surface_ref, audio_ptr, std::move(surface), std::move(audio_output),
                            config, /*restore_bookmark=*/true);
}

}  // namespace yacut::editor
