// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutPreviewEngine.h"

#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "preview_common/preview_host.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/platform/ios/ios_audio_output.hpp"
#include "yacut/platform/ios/ios_video_surface.hpp"
#include "yacut/sdk.hpp"

@interface YACutStageMetric ()
- (instancetype)initWithName:(NSString*)name
                       count:(NSUInteger)count
                       p50Ms:(double)p50Ms
                       p95Ms:(double)p95Ms
                presentP50Ms:(double)presentP50Ms
                  hasPresent:(BOOL)hasPresent;
@end

@implementation YACutStageMetric
- (instancetype)initWithName:(NSString*)name
                       count:(NSUInteger)count
                       p50Ms:(double)p50Ms
                       p95Ms:(double)p95Ms
                presentP50Ms:(double)presentP50Ms
                  hasPresent:(BOOL)hasPresent {
  self = [super init];
  if (self != nil) {
    _name = [name copy];
    _count = count;
    _p50Ms = p50Ms;
    _p95Ms = p95Ms;
    _presentP50Ms = presentP50Ms;
    _hasPresent = hasPresent;
  }
  return self;
}
@end

@interface YACutPreviewSnapshot ()
@property(nonatomic, assign, readwrite) double playheadMs;
@property(nonatomic, assign, readwrite) double durationMs;
@property(nonatomic, assign, readwrite) double progress;
@property(nonatomic, assign, readwrite) BOOL isPlaying;
@property(nonatomic, assign, readwrite) BOOL isLooping;
@property(nonatomic, assign, readwrite) BOOL isMuted;
@property(nonatomic, assign, readwrite) float volume;
@property(nonatomic, assign, readwrite) NSInteger canvasWidth;
@property(nonatomic, assign, readwrite) NSInteger canvasHeight;
@property(nonatomic, assign, readwrite) NSInteger fps;
@property(nonatomic, assign, readwrite) uint64_t presentedFrames;
@property(nonatomic, assign, readwrite) int64_t lastSeekUs;
@property(nonatomic, assign, readwrite) BOOL usingMetal;
@property(nonatomic, assign, readwrite) BOOL hdrEdrActive;
@property(nonatomic, assign, readwrite) float edrHeadroom;
@property(nonatomic, copy, readwrite) NSString* backendSummary;
@property(nonatomic, copy, readwrite) NSString* formattedTimecode;
@property(nonatomic, copy, readwrite) NSArray<YACutStageMetric*>* metrics;
@end

@implementation YACutPreviewSnapshot
@end

namespace {

using yacut::core::ErrorCode;
using yacut::core::Expected;
using yacut::core::Metrics;
using yacut::core::MetricsSink;
using yacut::core::PhaseSample;
using yacut::core::Status;
using yacut::core::WaitPhase;
using yacut::editor::EditorConfig;
using yacut::editor::ExportConfig;
using yacut::editor::YACutEditor;
using yacut::editor::YACutPlayer;
using yacut::platform::ios::IosAudioOutput;
using yacut::platform::ios::IosSurfaceConfig;
using yacut::platform::ios::IosVideoSurface;
using yacut::preview_common::DesktopAssetOpener;
using yacut::preview_common::PhaseBucket;
using yacut::preview_common::PreparedDraft;
using yacut::preview_common::PreviewOptions;
using yacut::preview_common::ScrubController;
using yacut::preview_common::ScrubPhaseKind;

struct StageMetricSummary {
  std::string name;
  std::size_t count = 0;
  double p50_ms = 0.0;
  double p95_ms = 0.0;
  double present_p50_ms = 0.0;
  bool has_present = false;
};

// 滑动 1s 窗口指标采集器：供 UI 实时轮询最近一秒各阶段耗时，无需打印 stdout。
class HudMetricsSink final : public MetricsSink {
 public:
  void on_phase(const PhaseSample& sample) override {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto now = std::chrono::steady_clock::now();
    if (!window_start_.has_value()) {
      window_start_ = now;
    } else if (now - *window_start_ >= std::chrono::seconds(1)) {
      snapshot_locked();
      current_.clear();
      window_start_ = now;
    }
    const char* key = (sample.phase == WaitPhase::present) ? "present"
                                                           : ((sample.phase == WaitPhase::wall)
                                                                  ? "wall"
                                                                  : nullptr);
    if (key == nullptr) {
      return;
    }
    current_[std::string(sample.node)][key].add(sample.duration.count());
  }

  std::vector<StageMetricSummary> latest() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return last_snapshot_;
  }

  void clear() {
    const std::lock_guard<std::mutex> lock(mu_);
    current_.clear();
    last_snapshot_.clear();
    window_start_.reset();
  }

 private:
  static double ns_to_ms(std::int64_t ns) noexcept {
    return static_cast<double>(ns) / 1'000'000.0;
  }

  void snapshot_locked() {
    std::vector<StageMetricSummary> out;
    out.reserve(current_.size());
    for (const auto& [stage, phases] : current_) {
      StageMetricSummary item;
      item.name = stage;
      if (const auto wit = phases.find("wall"); wit != phases.end() && !wit->second.empty()) {
        auto [p50, p95, avg] = wit->second.quantiles_ns();
        (void)avg;
        item.count = wit->second.count();
        item.p50_ms = ns_to_ms(p50);
        item.p95_ms = ns_to_ms(p95);
      }
      if (const auto pit = phases.find("present"); pit != phases.end() && !pit->second.empty()) {
        auto [p50, p95, avg] = pit->second.quantiles_ns();
        (void)p95;
        (void)avg;
        item.present_p50_ms = ns_to_ms(p50);
        item.has_present = true;
        if (item.count == 0U) {
          item.count = pit->second.count();
        }
      }
      if (item.count > 0U) {
        out.push_back(std::move(item));
      }
    }
    std::sort(out.begin(), out.end(),
              [](const StageMetricSummary& a, const StageMetricSummary& b) {
                return a.name < b.name;
              });
    last_snapshot_ = std::move(out);
  }

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::unordered_map<std::string, PhaseBucket>> current_;
  std::vector<StageMetricSummary> last_snapshot_;
  std::optional<std::chrono::steady_clock::time_point> window_start_;
};

struct EngineCore {
  std::mutex mutex;
  __weak CAMetalLayer* metal_layer = nil;
  std::uint32_t drawable_width = 1;
  std::uint32_t drawable_height = 1;
  bool aspect_fill = false;
  bool backgrounded = false;
  bool loop_enabled = true;
  bool muted = false;
  float volume = 1.0F;
  std::uint32_t fps = 30;

  std::unique_ptr<YACutEditor> editor;
  std::shared_ptr<IosVideoSurface> surface;
  std::shared_ptr<IosAudioOutput> audio_output;
  std::shared_ptr<HudMetricsSink> metrics_sink = std::make_shared<HudMetricsSink>();
  std::shared_ptr<Metrics> metrics;
  std::unique_ptr<ScrubController> scrub;
  std::chrono::nanoseconds duration{0};
  bool audio_degraded = false;

  std::atomic<bool> exporting{false};
  std::atomic<bool> export_cancel{false};
  std::thread export_thread;

  EngineCore() { metrics = std::make_shared<Metrics>(metrics_sink); }

  ~EngineCore() { teardown(); }

  void join_export() {
    export_cancel.store(true, std::memory_order_release);
    if (export_thread.joinable()) {
      export_thread.join();
    }
    exporting.store(false, std::memory_order_release);
  }

  void teardown_player_locked() {
    if (scrub != nullptr) {
      scrub->stop();
      scrub.reset();
    }
    if (editor != nullptr) {
      static_cast<void>(editor->detach_surface());
      editor.reset();
    }
    surface.reset();
    audio_output.reset();
    duration = std::chrono::nanoseconds::zero();
    audio_degraded = false;
    metrics_sink->clear();
  }

  void teardown() {
    join_export();
    std::lock_guard<std::mutex> lock(mutex);
    teardown_player_locked();
  }
};

std::string json_escape_string(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 8);
  for (char c : input) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

bool is_image_extension(const std::filesystem::path& path) {
  std::string ext = yacut::preview_common::utf8_path(path.extension());
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".heic" || ext == ".heif" ||
         ext == ".webp" || ext == ".bmp" || ext == ".tif" || ext == ".tiff" || ext == ".gif";
}

std::optional<PreparedDraft> prepare_image_draft(const std::filesystem::path& file_path) {
  const std::string path_utf8 = yacut::preview_common::utf8_path(file_path);
  NSString* ns_path = [NSString stringWithUTF8String:path_utf8.c_str()];
  if (ns_path == nil) {
    return std::nullopt;
  }
  NSURL* url = [NSURL fileURLWithPath:ns_path];
  CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
  if (src == nullptr) {
    return std::nullopt;
  }

  std::uint32_t width = 1280;
  std::uint32_t height = 720;
  CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr);
  if (props != nullptr) {
    NSNumber* pw = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyPixelWidth);
    NSNumber* ph = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
    NSNumber* orient = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyOrientation);
    if (pw != nil && ph != nil && pw.intValue > 0 && ph.intValue > 0) {
      width = static_cast<std::uint32_t>(pw.intValue);
      height = static_cast<std::uint32_t>(ph.intValue);
      // EXIF orientation 5..8 表示旋转 90°/270°，需对调画布宽高。
      if (orient != nil && orient.intValue >= 5 && orient.intValue <= 8) {
        std::swap(width, height);
      }
    }
    CFRelease(props);
  }
  CFRelease(src);

  // 限制单张大图画布长边不超过 1920，保证偶数尺寸和流畅渲染。
  constexpr std::uint32_t kMaxSide = 1920;
  const std::uint32_t max_dim = std::max(width, height);
  if (max_dim > kMaxSide) {
    const double scale = static_cast<double>(kMaxSide) / static_cast<double>(max_dim);
    width = std::max<std::uint32_t>(2U, static_cast<std::uint32_t>(width * scale));
    height = std::max<std::uint32_t>(2U, static_cast<std::uint32_t>(height * scale));
  }
  width = std::max<std::uint32_t>(2U, width & ~1U);
  height = std::max<std::uint32_t>(2U, height & ~1U);

  PreparedDraft out;
  out.display_name = file_path.filename();
  out.export_stem = file_path.stem().empty() ? std::filesystem::path("yacut_image") : file_path.stem();
  out.resource_root = yacut::preview_common::resolve_resource_root(file_path);

  const std::string escaped_file = json_escape_string(yacut::preview_common::utf8_path(out.display_name));
  out.draft_json = std::string(R"json({"version":2,"canvas":{"width":)json") +
                   std::to_string(width) + R"json(,"height":)json" + std::to_string(height) +
                   R"json(},"assets":{"img":{"path":")json" + escaped_file +
                   R"json("}},"tracks":[{"id":"t1","kind":"video","clips":[{"id":"c1","type":"image","asset":"img","timeline":{"start":0,"end":5000}}]}]})json";
  return out;
}

}  // namespace

@implementation YACutPreviewEngine {
  std::unique_ptr<EngineCore> _core;
}

- (instancetype)init {
  self = [super init];
  if (self != nil) {
    _core = std::make_unique<EngineCore>();
  }
  return self;
}

- (void)dealloc {
  if (_core != nullptr) {
    _core->teardown();
  }
}

- (void)attachMetalLayer:(CAMetalLayer*)layer
           drawableWidth:(uint32_t)widthPx
          drawableHeight:(uint32_t)heightPx {
  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->metal_layer = layer;
  _core->drawable_width = std::max<std::uint32_t>(1U, widthPx);
  _core->drawable_height = std::max<std::uint32_t>(1U, heightPx);
  if (_core->surface != nullptr) {
    _core->surface->set_drawable_size(_core->drawable_width, _core->drawable_height);
  }
}

- (void)updateDrawableWidth:(uint32_t)widthPx height:(uint32_t)heightPx {
  std::shared_ptr<IosVideoSurface> surf;
  const std::uint32_t w = std::max<std::uint32_t>(1U, widthPx);
  const std::uint32_t h = std::max<std::uint32_t>(1U, heightPx);
  {
    std::lock_guard<std::mutex> lock(_core->mutex);
    _core->drawable_width = w;
    _core->drawable_height = h;
    surf = _core->surface;
  }
  if (surf != nullptr) {
    surf->set_drawable_size(w, h);
  }
}

- (nullable NSString*)loadFileAtPath:(NSString*)path
                            autoPlay:(BOOL)autoPlay
                            warnings:(NSArray<NSString*>* _Nullable* _Nullable)outWarnings {
  if (path == nil || path.length == 0) {
    return @"文件路径为空";
  }

  _core->join_export();

  PreviewOptions opts;
  opts.input_path = std::filesystem::path(std::string(path.UTF8String));
  opts.fps = 30;
  opts.prefer_gpu = true;

  const std::optional<PreparedDraft> prepared =
      is_image_extension(opts.input_path) ? prepare_image_draft(opts.input_path)
                                         : yacut::preview_common::prepare_draft(opts);
  if (!prepared.has_value()) {
    return @"无法解析草稿或媒体文件（请确认格式受支持）";
  }

  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->teardown_player_locked();

  CAMetalLayer* layer = _core->metal_layer;
  if (layer == nil) {
    return @"Metal 渲染画布尚未挂载";
  }

  auto opener = std::make_shared<DesktopAssetOpener>();
  EditorConfig editor_cfg;
  editor_cfg.resource_root = prepared->resource_root;
  editor_cfg.asset_opener = opener;
  editor_cfg.fps = yacut::core::RationalFps{opts.fps, 1};
  editor_cfg.prefer_gpu = true;

  Expected<std::unique_ptr<YACutEditor>> created = YACutEditor::create(std::move(editor_cfg));
  if (!created) {
    return @"无法创建 YACutEditor 实例";
  }
  std::unique_ptr<YACutEditor> editor = std::move(created.value());
  static_cast<void>(yacut::register_default_backends(editor->backends()));
  editor->set_metrics(_core->metrics);

  const Status loaded = editor->load(prepared->draft_json);
  if (!loaded.ok()) {
    return [NSString stringWithFormat:@"草稿加载失败（错误码 %d）",
                                      static_cast<int>(loaded.error())];
  }
  if (outWarnings != nullptr) {
    NSMutableArray<NSString*>* warns = [NSMutableArray array];
    for (const std::string& w : editor->warnings()) {
      NSString* s = [NSString stringWithUTF8String:w.c_str()];
      if (s != nil) {
        [warns addObject:s];
      }
    }
    *outWarnings = warns;
  }
  if (editor->duration().count() <= 0) {
    return @"草稿没有可播放的内容";
  }

  IosSurfaceConfig surf_cfg;
  surf_cfg.ca_metal_layer = (__bridge void*)layer;
  surf_cfg.width = _core->drawable_width;
  surf_cfg.height = _core->drawable_height;
  surf_cfg.fill_mode =
      _core->aspect_fill ? yacut::core::FillMode::aspect_fill : yacut::core::FillMode::aspect_fit;
  surf_cfg.enable_hdr_edr = true;

  auto surface = std::make_shared<IosVideoSurface>(surf_cfg);
  surface->set_backgrounded(_core->backgrounded);

  auto audio_out = std::make_shared<IosAudioOutput>();
  Status attached = editor->attach_surface(surface, audio_out);
  if (!attached.ok()) {
    return [NSString stringWithFormat:@"无法绑定渲染画布或打开解码器（错误码 %d）",
                                      static_cast<int>(attached.error())];
  }
  const bool degraded = editor->player().silent_audio_fallback();

  YACutPlayer& player = editor->player();
  static_cast<void>(player.set_loop(_core->loop_enabled));
  static_cast<void>(player.set_mute(_core->muted));
  static_cast<void>(player.set_volume(_core->volume));

  // 同步预呈首帧，提前完成解码器、字体、.yafx 着色器与 MetalLayerPresenter 冷初始化。
  static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));

  if (autoPlay && !_core->backgrounded) {
    if (!player.play().ok()) {
      static_cast<void>(editor->detach_surface());
      return @"启动播放失败";
    }
  }

  _core->duration = editor->duration();
  _core->fps = editor->fps().num > 0 ? static_cast<std::uint32_t>(editor->fps().num) : 30U;
  _core->scrub = std::make_unique<ScrubController>(editor->player(), _core->duration);
  _core->surface = std::move(surface);
  _core->audio_output = std::move(audio_out);
  _core->audio_degraded = degraded;
  _core->editor = std::move(editor);
  return nil;
}

- (void)play {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->editor != nullptr && !_core->backgrounded) {
    static_cast<void>(_core->editor->player().play());
  }
}

- (void)pause {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->editor != nullptr) {
    static_cast<void>(_core->editor->player().pause());
  }
}

- (void)togglePlayPause {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->editor == nullptr) {
    return;
  }
  YACutPlayer& player = _core->editor->player();
  if (player.snapshot().state == yacut::core::TransportState::playing) {
    static_cast<void>(player.pause());
  } else if (!_core->backgrounded) {
    static_cast<void>(player.play());
  }
}

- (void)stopAndRewind {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->editor != nullptr) {
    YACutPlayer& player = _core->editor->player();
    static_cast<void>(player.stop());
    static_cast<void>(player.seek(std::chrono::nanoseconds::zero()));
  }
}

- (void)seekToMs:(double)ms {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->editor == nullptr) {
    return;
  }
  const auto target = std::chrono::nanoseconds{
      static_cast<std::int64_t>(std::max(0.0, ms) * 1'000'000.0)};
  const auto clamped = std::clamp(target, std::chrono::nanoseconds::zero(), _core->duration);
  static_cast<void>(_core->editor->player().seek(clamped));
}

- (void)stepByMs:(double)deltaMs {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->editor == nullptr) {
    return;
  }
  YACutPlayer& player = _core->editor->player();
  const auto cur = player.snapshot().playhead;
  const auto delta = std::chrono::nanoseconds{static_cast<std::int64_t>(deltaMs * 1'000'000.0)};
  const auto target = std::clamp(cur + delta, std::chrono::nanoseconds::zero(), _core->duration);
  static_cast<void>(player.seek(target));
}

- (void)beginScrubAtFraction:(double)fraction {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->scrub != nullptr) {
    _core->scrub->on_scrub(ScrubPhaseKind::begin, std::clamp(fraction, 0.0, 1.0));
  }
}

- (void)scrubToFraction:(double)fraction {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->scrub != nullptr) {
    _core->scrub->on_scrub(ScrubPhaseKind::move, std::clamp(fraction, 0.0, 1.0));
  }
}

- (void)endScrubAtFraction:(double)fraction {
  std::lock_guard<std::mutex> lock(_core->mutex);
  if (_core->scrub != nullptr) {
    _core->scrub->on_scrub(ScrubPhaseKind::end, std::clamp(fraction, 0.0, 1.0));
  }
}

- (void)setLoopEnabled:(BOOL)enabled {
  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->loop_enabled = (enabled == YES);
  if (_core->editor != nullptr) {
    static_cast<void>(_core->editor->player().set_loop(_core->loop_enabled));
  }
}

- (void)setMuted:(BOOL)muted {
  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->muted = (muted == YES);
  if (_core->editor != nullptr) {
    static_cast<void>(_core->editor->player().set_mute(_core->muted));
  }
}

- (void)setVolume:(float)volume {
  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->volume = std::clamp(volume, 0.0F, 2.0F);
  if (_core->editor != nullptr) {
    static_cast<void>(_core->editor->player().set_volume(_core->volume));
  }
}

- (void)setFillModeAspectFill:(BOOL)aspectFill {
  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->aspect_fill = (aspectFill == YES);
  if (_core->surface != nullptr) {
    _core->surface->set_fill_mode(_core->aspect_fill ? yacut::core::FillMode::aspect_fill
                                                     : yacut::core::FillMode::aspect_fit);
  }
  if (_core->editor != nullptr &&
      _core->editor->player().snapshot().state != yacut::core::TransportState::playing) {
    const auto cur = _core->editor->player().snapshot().playhead;
    static_cast<void>(_core->editor->player().seek(cur));
  }
}

- (void)setBackgrounded:(BOOL)backgrounded {
  std::lock_guard<std::mutex> lock(_core->mutex);
  _core->backgrounded = (backgrounded == YES);
  if (_core->backgrounded && _core->editor != nullptr &&
      _core->editor->player().snapshot().state == yacut::core::TransportState::playing) {
    static_cast<void>(_core->editor->player().pause());
  }
  if (_core->surface != nullptr) {
    _core->surface->set_backgrounded(_core->backgrounded);
  }
}

- (YACutPreviewSnapshot*)snapshot {
  YACutPreviewSnapshot* out = [[YACutPreviewSnapshot alloc] init];
  std::lock_guard<std::mutex> lock(_core->mutex);
  out.isLooping = _core->loop_enabled ? YES : NO;
  out.isMuted = _core->muted ? YES : NO;
  out.volume = _core->volume;
  out.fps = static_cast<NSInteger>(_core->fps);

  if (_core->editor != nullptr) {
    const auto snap = _core->editor->player().snapshot();
    const auto pos = (_core->scrub != nullptr) ? _core->scrub->display_position() : snap.playhead;
    const auto dur = _core->duration;
    out.playheadMs = static_cast<double>(pos.count()) / 1'000'000.0;
    out.durationMs = static_cast<double>(dur.count()) / 1'000'000.0;
    out.progress = dur.count() > 0
                       ? std::clamp(static_cast<double>(pos.count()) / static_cast<double>(dur.count()),
                                    0.0, 1.0)
                       : 0.0;
    out.isPlaying = (snap.state == yacut::core::TransportState::playing) ? YES : NO;
    out.canvasWidth = static_cast<NSInteger>(_core->editor->canvas_width());
    out.canvasHeight = static_cast<NSInteger>(_core->editor->canvas_height());
    out.lastSeekUs = (_core->scrub != nullptr) ? _core->scrub->last_seek_us() : 0;
    const std::string tc = yacut::preview_common::format_timecode(pos);
    out.formattedTimecode = [NSString stringWithUTF8String:tc.c_str()] ?: @"00:00.000";
  } else {
    out.formattedTimecode = @"00:00.000";
  }

  if (_core->surface != nullptr) {
    out.presentedFrames = _core->surface->presented();
    out.usingMetal = _core->surface->using_metal() ? YES : NO;
    out.hdrEdrActive = _core->surface->hdr_edr_active() ? YES : NO;
    out.edrHeadroom = _core->surface->display_edr_headroom();
  }

  if (out.usingMetal) {
    if (out.hdrEdrActive) {
      out.backendSummary =
          [NSString stringWithFormat:@"Metal GPU · HDR EDR (%.1fx)", out.edrHeadroom];
    } else if (_core->audio_degraded) {
      out.backendSummary = @"Metal GPU 零回读 · 静音兜底";
    } else {
      out.backendSummary = @"Metal GPU 零回读 · AudioQueue";
    }
  } else {
    out.backendSummary = @"待加载";
  }

  NSMutableArray<YACutStageMetric*>* metric_arr = [NSMutableArray array];
  for (const StageMetricSummary& m : _core->metrics_sink->latest()) {
    NSString* name = [NSString stringWithUTF8String:m.name.c_str()] ?: @"";
    [metric_arr addObject:[[YACutStageMetric alloc] initWithName:name
                                                           count:m.count
                                                           p50Ms:m.p50_ms
                                                           p95Ms:m.p95_ms
                                                    presentP50Ms:m.present_p50_ms
                                                      hasPresent:m.has_present ? YES : NO]];
  }
  out.metrics = metric_arr;
  return out;
}

- (BOOL)startExportToPath:(NSString*)outputPath
               presetName:(NSString*)presetName
                 progress:(void (^)(double progress))progressHandler
               completion:(void (^)(BOOL success, NSString* _Nullable errorMessage))completion {
  if (outputPath == nil || outputPath.length == 0) {
    return NO;
  }
  if (_core->exporting.exchange(true, std::memory_order_acq_rel)) {
    return NO;
  }

  std::unique_ptr<YACutEditor> cloned;
  ExportConfig export_cfg;
  {
    std::lock_guard<std::mutex> lock(_core->mutex);
    if (_core->editor == nullptr) {
      _core->exporting.store(false, std::memory_order_release);
      return NO;
    }
    Expected<std::unique_ptr<YACutEditor>> copy = _core->editor->clone();
    if (!copy) {
      _core->exporting.store(false, std::memory_order_release);
      return NO;
    }
    cloned = std::move(copy.value());
    export_cfg.output_path = std::string(outputPath.UTF8String);
    export_cfg.video.fps = _core->editor->fps();

    if (presetName != nil && presetName.length > 0) {
      if (const auto preset = yacut::editor::parse_export_preset(presetName.UTF8String);
          preset.has_value()) {
        export_cfg = yacut::editor::make_export_config(*preset, export_cfg.output_path);
        export_cfg.video.fps = _core->editor->fps();
      }
    }
  }

  if (_core->export_thread.joinable()) {
    _core->export_thread.join();
  }
  _core->export_cancel.store(false, std::memory_order_release);

  EngineCore* core_ptr = _core.get();
  std::shared_ptr<YACutEditor> export_editor(std::move(cloned));
  _core->export_thread = std::thread([core_ptr, export_editor = std::move(export_editor),
                                      export_cfg, progressHandler, completion]() mutable {
    Status attached = export_editor->attach_exporter(export_cfg);
    if (!attached.ok()) {
      core_ptr->exporting.store(false, std::memory_order_release);
      dispatch_async(dispatch_get_main_queue(), ^{
        if (completion != nil) {
          completion(NO, @"导出器初始化失败");
        }
      });
      return;
    }

    auto& exporter = export_editor->exporter();
    exporter.set_progress_callback([progressHandler](const yacut::editor::ExportSnapshot& prog) {
      const double p = std::clamp(prog.progress, 0.0, 1.0);
      dispatch_async(dispatch_get_main_queue(), ^{
        if (progressHandler != nil) {
          progressHandler(p);
        }
      });
    });

    const Status started = exporter.start();
    if (!started.ok()) {
      static_cast<void>(export_editor->detach_target());
      core_ptr->exporting.store(false, std::memory_order_release);
      dispatch_async(dispatch_get_main_queue(), ^{
        if (completion != nil) {
          completion(NO, @"启动导出失败");
        }
      });
      return;
    }

    while (exporter.running()) {
      if (core_ptr->export_cancel.load(std::memory_order_acquire)) {
        exporter.cancel();
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }

    const Status final_st = exporter.wait();
    static_cast<void>(export_editor->detach_target());
    const bool cancelled = core_ptr->export_cancel.load(std::memory_order_acquire);
    core_ptr->exporting.store(false, std::memory_order_release);

    dispatch_async(dispatch_get_main_queue(), ^{
      if (completion != nil) {
        if (final_st.ok()) {
          completion(YES, nil);
        } else if (cancelled) {
          completion(NO, @"导出已取消");
        } else {
          completion(NO, @"导出失败（请检查编码器与磁盘空间）");
        }
      }
    });
  });

  return YES;
}

- (void)cancelExport {
  _core->export_cancel.store(true, std::memory_order_release);
}

- (BOOL)isExporting {
  return _core->exporting.load(std::memory_order_acquire) ? YES : NO;
}

- (void)shutdown {
  _core->teardown();
}

@end
