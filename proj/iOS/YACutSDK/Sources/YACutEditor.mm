// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutInternal.h"

#include "yacut/editor/presets.hpp"
#include "yacut/sdk.hpp"

@implementation YACutEditorConfig
- (instancetype)init {
  self = [super init];
  if (self != nil) {
    _resourceRoot = @".";
    _fpsNum = 30;
    _fpsDen = 1;
    _preferGPU = YES;
    _workingPrecision = YACutWorkingPrecisionAutoDetect;
    _workingColorSpace = YACutWorkingColorSpaceBT709SDR;
    _enableMetrics = NO;
  }
  return self;
}
@end

@interface YACutClipBounds ()
@property(nonatomic, copy, readwrite) NSString* trackId;
@property(nonatomic, copy, readwrite) NSString* clipId;
@property(nonatomic, assign, readwrite) uint32_t layer;
@property(nonatomic, assign, readwrite) CGRect normalizedRect;
@end

@implementation YACutClipBounds
@end

namespace {

yacut::editor::WorkingPrecision to_cpp_precision(YACutWorkingPrecision p) noexcept {
  switch (p) {
    case YACutWorkingPrecisionBit8:
      return yacut::editor::WorkingPrecision::bit8;
    case YACutWorkingPrecisionFloat16:
      return yacut::editor::WorkingPrecision::float16;
    case YACutWorkingPrecisionAutoDetect:
      return yacut::editor::WorkingPrecision::auto_detect;
  }
  return yacut::editor::WorkingPrecision::auto_detect;
}

yacut::editor::WorkingColorSpace to_cpp_color_space(YACutWorkingColorSpace cs) noexcept {
  switch (cs) {
    case YACutWorkingColorSpaceDisplayP3:
      return yacut::editor::WorkingColorSpace::display_p3;
    case YACutWorkingColorSpaceBT2020HDR:
      return yacut::editor::WorkingColorSpace::bt2020_hdr;
    case YACutWorkingColorSpaceACEScg:
      return yacut::editor::WorkingColorSpace::aces_cg;
    case YACutWorkingColorSpaceBT709SDR:
      return yacut::editor::WorkingColorSpace::bt709_sdr;
  }
  return yacut::editor::WorkingColorSpace::bt709_sdr;
}

yacut::editor::ExportConfig to_cpp_export_config(YACutExportConfig* cfg,
                                                 const yacut::editor::YACutEditor& editor) {
  yacut::editor::ExportConfig out{};
  const std::string output_path = cfg.outputPath != nil ? std::string(cfg.outputPath.UTF8String) : "";
  if (cfg.presetName != nil && cfg.presetName.length > 0) {
    if (const auto preset = yacut::editor::parse_export_preset(cfg.presetName.UTF8String);
        preset.has_value()) {
      out = yacut::editor::make_export_config(*preset, output_path);
    } else {
      out.output_path = output_path;
    }
  } else {
    out.output_path = output_path;
  }

  if (cfg.containerFormat != nil && cfg.containerFormat.length > 0) {
    out.container.format = std::string(cfg.containerFormat.UTF8String);
  }
  out.container.fast_start = (cfg.fastStart == YES);
  if (cfg.width > 0) {
    out.video.width = cfg.width;
  }
  if (cfg.height > 0) {
    out.video.height = cfg.height;
  }
  if (cfg.fpsNum > 0 && cfg.fpsDen > 0) {
    out.video.fps = yacut::core::RationalFps{cfg.fpsNum, cfg.fpsDen};
  } else {
    out.video.fps = editor.fps();
  }
  if (cfg.exportInMs > 0.0) {
    out.export_in = yacut::ios_sdk::ms_to_ns(cfg.exportInMs);
  }
  if (cfg.exportOutMs > 0.0) {
    out.export_out = yacut::ios_sdk::ms_to_ns(cfg.exportOutMs);
  }
  return out;
}

YACutClipBounds* convert_clip_bounds(const yacut::editor::ClipBounds& b, uint32_t canvas_w,
                                     uint32_t canvas_h) {
  YACutClipBounds* out = [[YACutClipBounds alloc] init];
  out.trackId = yacut::ios_sdk::to_nsstring(b.track_id);
  out.clipId = yacut::ios_sdk::to_nsstring(b.clip_id);
  out.layer = b.layer;
  const double inv_w = canvas_w > 0 ? 1.0 / static_cast<double>(canvas_w) : 0.0;
  const double inv_h = canvas_h > 0 ? 1.0 / static_cast<double>(canvas_h) : 0.0;
  out.normalizedRect = CGRectMake(b.bounds.min_x * inv_w, b.bounds.min_y * inv_h,
                                  b.bounds.width() * inv_w, b.bounds.height() * inv_h);
  return out;
}

}  // namespace

@implementation YACutEditor {
  std::shared_ptr<yacut::ios_sdk::EditorState> _state;
  YACutPlayer* _player;
  YACutExporter* _exporter;
  YACutGrabber* _grabber;
}

- (instancetype)initWithState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state {
  self = [super init];
  if (self != nil) {
    _state = std::move(state);
    _player = [[YACutPlayer alloc] initWithEditorState:_state];
    _exporter = [[YACutExporter alloc] initWithEditorState:_state];
    _grabber = [[YACutGrabber alloc] initWithEditorState:_state];
  }
  return self;
}

+ (nullable instancetype)editorWithConfig:(YACutEditorConfig*)config
                                    error:(NSError* _Nullable* _Nullable)error {
  yacut::editor::EditorConfig cfg{};
  cfg.resource_root =
      config.resourceRoot != nil ? std::string(config.resourceRoot.UTF8String) : std::string(".");
  cfg.asset_opener = std::make_shared<yacut::ios_sdk::LocalFileAssetOpener>();
  cfg.fps = yacut::core::RationalFps{std::max<uint32_t>(1U, config.fpsNum),
                                     std::max<uint32_t>(1U, config.fpsDen)};
  cfg.prefer_gpu = (config.preferGPU == YES);
  cfg.working_precision = to_cpp_precision(config.workingPrecision);
  cfg.working_color_space = to_cpp_color_space(config.workingColorSpace);

  auto created = yacut::editor::YACutEditor::create(std::move(cfg));
  if (!created) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(created.error());
    }
    return nil;
  }

  auto state = std::make_shared<yacut::ios_sdk::EditorState>();
  state->editor = std::move(created.value());
  static_cast<void>(yacut::register_default_backends(state->editor->backends()));

  if (config.enableMetrics) {
    state->metrics_sink = std::make_shared<yacut::ios_sdk::HudMetricsSink>();
    state->metrics = std::make_shared<yacut::core::Metrics>(state->metrics_sink);
    state->editor->set_metrics(state->metrics);
  }
  return [[YACutEditor alloc] initWithState:std::move(state)];
}

- (YACutPlayer*)player {
  return _player;
}

- (YACutExporter*)exporter {
  return _exporter;
}

- (YACutGrabber*)grabber {
  return _grabber;
}

- (BOOL)loadDraftJSON:(NSString*)json error:(NSError* _Nullable* _Nullable)error {
  if (json == nil || json.length == 0) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::invalid_argument, error,
                                      @"草稿 JSON 为空");
  }
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->load(std::string(json.UTF8String)), error);
}

- (BOOL)updateParamsPatchJSON:(NSString*)patchJSON error:(NSError* _Nullable* _Nullable)error {
  if (patchJSON == nil || patchJSON.length == 0) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::invalid_argument, error);
  }
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(
      _state->editor->update_params(std::string(patchJSON.UTF8String)), error);
}

- (BOOL)registerEffectPackage:(NSString*)packageId
                    localPath:(NSString*)localPath
                        error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(
      _state->editor->register_effect_package(std::string(packageId.UTF8String),
                                              std::filesystem::path(localPath.UTF8String)),
      error);
}

- (void)unregisterEffectPackage:(NSString*)packageId {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor != nullptr) {
    _state->editor->unregister_effect_package(std::string(packageId.UTF8String));
  }
}

- (BOOL)loaded {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->loaded()) ? YES : NO;
}

- (uint32_t)canvasWidth {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return _state->editor != nullptr ? _state->editor->canvas_width() : 0U;
}

- (uint32_t)canvasHeight {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return _state->editor != nullptr ? _state->editor->canvas_height() : 0U;
}

- (double)durationMs {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return _state->editor != nullptr ? yacut::ios_sdk::ns_to_ms(_state->editor->duration()) : 0.0;
}

- (uint32_t)fpsNum {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return _state->editor != nullptr ? _state->editor->fps().num : 30U;
}

- (uint32_t)fpsDen {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return _state->editor != nullptr ? _state->editor->fps().den : 1U;
}

- (NSArray<NSString*>*)warnings {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return @[];
  }
  const auto& warns = _state->editor->warnings();
  NSMutableArray<NSString*>* out = [NSMutableArray arrayWithCapacity:warns.size()];
  for (const std::string& w : warns) {
    [out addObject:yacut::ios_sdk::to_nsstring(w)];
  }
  return out;
}

- (YACutEditorTarget)currentTarget {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return YACutEditorTargetNone;
  }
  switch (_state->editor->current_target()) {
    case yacut::editor::EditorTarget::player:
      return YACutEditorTargetPlayer;
    case yacut::editor::EditorTarget::exporter:
      return YACutEditorTargetExporter;
    case yacut::editor::EditorTarget::grabber:
      return YACutEditorTargetGrabber;
    case yacut::editor::EditorTarget::none:
      return YACutEditorTargetNone;
  }
  return YACutEditorTargetNone;
}

- (BOOL)usingGPURenderer {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->using_gpu_renderer()) ? YES : NO;
}

- (nullable YACutClipBounds*)hitTestAtMs:(double)ms normX:(double)normX normY:(double)normY {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return nil;
  }
  const auto hit = _state->editor->hit_test(yacut::ios_sdk::ms_to_ns(std::max(0.0, ms)), normX, normY);
  if (!hit.has_value()) {
    return nil;
  }
  return convert_clip_bounds(*hit, _state->editor->canvas_width(), _state->editor->canvas_height());
}

- (NSArray<YACutClipBounds*>*)queryLayerBoundsAtMs:(double)ms {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return @[];
  }
  const auto list = _state->editor->query_layer_bounds(yacut::ios_sdk::ms_to_ns(std::max(0.0, ms)));
  NSMutableArray<YACutClipBounds*>* out = [NSMutableArray arrayWithCapacity:list.size()];
  const uint32_t cw = _state->editor->canvas_width();
  const uint32_t ch = _state->editor->canvas_height();
  for (const auto& b : list) {
    [out addObject:convert_clip_bounds(b, cw, ch)];
  }
  return out;
}

- (NSString*)dumpPlan {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return @"";
  }
  return yacut::ios_sdk::to_nsstring(_state->editor->dump_plan());
}

- (NSString*)dumpPlanAtMs:(double)ms {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return @"";
  }
  return yacut::ios_sdk::to_nsstring(
      _state->editor->dump_plan(yacut::ios_sdk::ms_to_ns(std::max(0.0, ms))));
}

- (nullable YACutEditor*)cloneEditorWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
    return nil;
  }
  auto cloned = _state->editor->clone();
  if (!cloned) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(cloned.error());
    }
    return nil;
  }
  auto new_state = std::make_shared<yacut::ios_sdk::EditorState>();
  new_state->editor = std::move(cloned.value());
  return [[YACutEditor alloc] initWithState:std::move(new_state)];
}

- (BOOL)attachOrRetargetPlayer:(BOOL)isRetarget
                    metalLayer:(CAMetalLayer*)layer
                 drawableWidth:(uint32_t)widthPx
                drawableHeight:(uint32_t)heightPx
                        config:(nullable YACutPlayerConfig*)config
                         error:(NSError* _Nullable* _Nullable)error {
  if (layer == nil) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::invalid_argument, error,
                                      @"CAMetalLayer 为空");
  }
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }

  YACutPlayerConfig* cfg = config != nil ? config : [[YACutPlayerConfig alloc] init];

  yacut::platform::ios::IosSurfaceConfig surf_cfg{};
  surf_cfg.ca_metal_layer = (__bridge void*)layer;
  surf_cfg.width = std::max<uint32_t>(1U, widthPx);
  surf_cfg.height = std::max<uint32_t>(1U, heightPx);
  surf_cfg.fill_mode = yacut::ios_sdk::to_cpp_fill_mode(cfg.fillMode);
  surf_cfg.enable_hdr_edr = (cfg.enableHDREDR == YES);

  auto surface = std::make_shared<yacut::platform::ios::IosVideoSurface>(surf_cfg);
  surface->set_backgrounded(_state->backgrounded);

  std::shared_ptr<yacut::platform::ios::IosAudioOutput> audio_out;
  if (cfg.enableAudio) {
    audio_out = std::make_shared<yacut::platform::ios::IosAudioOutput>();
  }

  yacut::editor::PlayerConfig player_cfg{};
  if (cfg.fpsNum > 0 && cfg.fpsDen > 0) {
    player_cfg.fps = yacut::core::RationalFps{cfg.fpsNum, cfg.fpsDen};
  }
  player_cfg.fill_mode = surf_cfg.fill_mode;
  player_cfg.preview_scale = std::clamp(cfg.previewScale, 0.1F, 1.0F);
  player_cfg.allow_silent_audio_fallback = (cfg.allowSilentAudioFallback == YES);

  const auto st =
      isRetarget ? _state->editor->retarget_to_player(surface, audio_out, player_cfg)
                 : _state->editor->attach_surface(surface, audio_out, player_cfg);
  if (!st.ok()) {
    return yacut::ios_sdk::fill_error(st, error);
  }

  _state->surface = std::move(surface);
  _state->audio_output = std::move(audio_out);
  _state->last_fill_mode = surf_cfg.fill_mode;
  _state->last_enable_hdr_edr = surf_cfg.enable_hdr_edr;
  _state->last_enable_audio = (cfg.enableAudio == YES);
  _state->last_player_config = player_cfg;
  return YES;
}

- (BOOL)attachPlayerWithMetalLayer:(CAMetalLayer*)layer
                     drawableWidth:(uint32_t)widthPx
                    drawableHeight:(uint32_t)heightPx
                            config:(nullable YACutPlayerConfig*)config
                             error:(NSError* _Nullable* _Nullable)error {
  return [self attachOrRetargetPlayer:NO
                           metalLayer:layer
                        drawableWidth:widthPx
                       drawableHeight:heightPx
                               config:config
                                error:error];
}

- (BOOL)retargetToPlayerWithMetalLayer:(CAMetalLayer*)layer
                         drawableWidth:(uint32_t)widthPx
                        drawableHeight:(uint32_t)heightPx
                                config:(nullable YACutPlayerConfig*)config
                                 error:(NSError* _Nullable* _Nullable)error {
  return [self attachOrRetargetPlayer:YES
                           metalLayer:layer
                        drawableWidth:widthPx
                       drawableHeight:heightPx
                               config:config
                                error:error];
}

- (BOOL)attachExporterWithConfig:(YACutExportConfig*)config
                           error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  const auto cpp_cfg = to_cpp_export_config(config, *_state->editor);
  return yacut::ios_sdk::fill_error(_state->editor->attach_exporter(cpp_cfg), error);
}

- (BOOL)retargetToExporterWithConfig:(YACutExportConfig*)config
                               error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  const auto cpp_cfg = to_cpp_export_config(config, *_state->editor);
  const auto st = _state->editor->retarget_to_exporter(cpp_cfg);
  if (st.ok()) {
    _state->surface.reset();
    _state->audio_output.reset();
  }
  return yacut::ios_sdk::fill_error(st, error);
}

- (BOOL)attachGrabberWithConfig:(nullable YACutGrabberConfig*)config
                          error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::GrabberConfig cpp_cfg{};
  if (config != nil && config.preferredImageEncoder != nil) {
    cpp_cfg.preferred_image_encoder = std::string(config.preferredImageEncoder.UTF8String);
  }
  return yacut::ios_sdk::fill_error(_state->editor->attach_grabber(cpp_cfg), error);
}

- (BOOL)retargetToGrabberWithConfig:(nullable YACutGrabberConfig*)config
                              error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::GrabberConfig cpp_cfg{};
  if (config != nil && config.preferredImageEncoder != nil) {
    cpp_cfg.preferred_image_encoder = std::string(config.preferredImageEncoder.UTF8String);
  }
  const auto st = _state->editor->retarget_to_grabber(cpp_cfg);
  if (st.ok()) {
    _state->surface.reset();
    _state->audio_output.reset();
  }
  return yacut::ios_sdk::fill_error(st, error);
}

- (BOOL)detachTargetWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  const auto st = _state->editor->detach_target();
  if (st.ok()) {
    _state->surface.reset();
    _state->audio_output.reset();
  }
  return yacut::ios_sdk::fill_error(st, error);
}

- (BOOL)releaseResourcesWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return YES;
  }
  const auto st = _state->editor->release_resources();
  _state->surface.reset();
  _state->audio_output.reset();
  if (_state->metrics_sink != nullptr) {
    _state->metrics_sink->clear();
  }
  return yacut::ios_sdk::fill_error(st, error);
}

- (BOOL)suspendWithLevel:(YACutSuspendLevel)level
                   error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  const yacut::editor::SuspendLevel cpp_level =
      (level == YACutSuspendLevelDeep) ? yacut::editor::SuspendLevel::deep
                                       : yacut::editor::SuspendLevel::light;
  const auto st = _state->editor->suspend(cpp_level);
  if (st.ok()) {
    _state->surface.reset();
    if (cpp_level == yacut::editor::SuspendLevel::deep) {
      _state->audio_output.reset();
      if (_state->metrics_sink != nullptr) {
        _state->metrics_sink->clear();
      }
    }
  }
  return yacut::ios_sdk::fill_error(st, error);
}

- (BOOL)resumePlayerWithMetalLayer:(CAMetalLayer*)layer
                     drawableWidth:(uint32_t)widthPx
                    drawableHeight:(uint32_t)heightPx
                            config:(nullable YACutPlayerConfig*)config
                    resumePlayback:(BOOL)resumePlayback
                             error:(NSError* _Nullable* _Nullable)error {
  if (layer == nil) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::invalid_argument, error,
                                      @"CAMetalLayer 为空");
  }
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }

  const bool has_explicit_cfg = (config != nil);
  YACutPlayerConfig* cfg = has_explicit_cfg ? config : [[YACutPlayerConfig alloc] init];

  yacut::platform::ios::IosSurfaceConfig surf_cfg{};
  surf_cfg.ca_metal_layer = (__bridge void*)layer;
  surf_cfg.width = std::max<uint32_t>(1U, widthPx);
  surf_cfg.height = std::max<uint32_t>(1U, heightPx);
  surf_cfg.fill_mode =
      has_explicit_cfg ? yacut::ios_sdk::to_cpp_fill_mode(cfg.fillMode) : _state->last_fill_mode;
  surf_cfg.enable_hdr_edr =
      has_explicit_cfg ? (cfg.enableHDREDR == YES) : _state->last_enable_hdr_edr;

  auto surface = std::make_shared<yacut::platform::ios::IosVideoSurface>(surf_cfg);
  surface->set_backgrounded(_state->backgrounded);

  const bool want_audio = has_explicit_cfg ? (cfg.enableAudio == YES) : _state->last_enable_audio;
  std::shared_ptr<yacut::platform::ios::IosAudioOutput> audio_out;
  if (want_audio) {
    audio_out = _state->audio_output != nullptr
                    ? _state->audio_output
                    : std::make_shared<yacut::platform::ios::IosAudioOutput>();
  }

  yacut::editor::PlayerConfig player_cfg = _state->last_player_config;
  if (has_explicit_cfg) {
    player_cfg = yacut::editor::PlayerConfig{};
    if (cfg.fpsNum > 0 && cfg.fpsDen > 0) {
      player_cfg.fps = yacut::core::RationalFps{cfg.fpsNum, cfg.fpsDen};
    }
    player_cfg.fill_mode = surf_cfg.fill_mode;
    player_cfg.preview_scale = std::clamp(cfg.previewScale, 0.1F, 1.0F);
    player_cfg.allow_silent_audio_fallback = (cfg.allowSilentAudioFallback == YES);
  }

  const auto st = _state->editor->resume_player(surface, audio_out, player_cfg,
                                                resumePlayback == YES);
  if (!st.ok()) {
    return yacut::ios_sdk::fill_error(st, error);
  }

  _state->surface = std::move(surface);
  _state->audio_output = std::move(audio_out);
  _state->last_fill_mode = surf_cfg.fill_mode;
  _state->last_enable_hdr_edr = surf_cfg.enable_hdr_edr;
  _state->last_enable_audio = want_audio;
  _state->last_player_config = player_cfg;
  return YES;
}

- (BOOL)replaceSurfaceWithMetalLayer:(nullable CAMetalLayer*)layer
                       drawableWidth:(uint32_t)widthPx
                      drawableHeight:(uint32_t)heightPx
                               error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }

  if (layer == nil) {
    const auto st = _state->editor->replace_surface(nullptr);
    if (st.ok()) {
      _state->surface.reset();
    }
    return yacut::ios_sdk::fill_error(st, error);
  }

  yacut::platform::ios::IosSurfaceConfig surf_cfg{};
  surf_cfg.ca_metal_layer = (__bridge void*)layer;
  surf_cfg.width = std::max<uint32_t>(1U, widthPx);
  surf_cfg.height = std::max<uint32_t>(1U, heightPx);
  surf_cfg.fill_mode = _state->last_fill_mode;
  surf_cfg.enable_hdr_edr = _state->last_enable_hdr_edr;

  auto surface = std::make_shared<yacut::platform::ios::IosVideoSurface>(surf_cfg);
  surface->set_backgrounded(_state->backgrounded);

  const auto st = _state->editor->replace_surface(surface);
  if (!st.ok()) {
    return yacut::ios_sdk::fill_error(st, error);
  }
  _state->surface = std::move(surface);
  return YES;
}

- (void)trimMemory {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor != nullptr) {
    _state->editor->trim_memory();
  }
}

- (void)setRuntimeEventHandler:(nullable YACutRuntimeEventHandler)handler {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return;
  }
  if (handler == nil) {
    _state->editor->set_runtime_event_callback({});
    return;
  }
  YACutRuntimeEventHandler copied = [handler copy];
  _state->editor->set_runtime_event_callback(
      [copied](const yacut::editor::RuntimeEvent& event) {
        YACutRuntimeEvent* objc_event = [[YACutRuntimeEvent alloc] initWithCppEvent:event];
        dispatch_async(dispatch_get_main_queue(), ^{
          copied(objc_event);
        });
      });
}

- (void)updateDrawableWidth:(uint32_t)widthPx height:(uint32_t)heightPx {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    surf = _state->surface;
  }
  if (surf != nullptr) {
    surf->set_drawable_size(std::max<uint32_t>(1U, widthPx), std::max<uint32_t>(1U, heightPx));
  }
}

- (void)setSurfaceFillMode:(YACutFillMode)fillMode {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    surf = _state->surface;
  }
  if (surf != nullptr) {
    surf->set_fill_mode(yacut::ios_sdk::to_cpp_fill_mode(fillMode));
  }
}

- (void)setBackgrounded:(BOOL)backgrounded {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    _state->backgrounded = (backgrounded == YES);
    surf = _state->surface;
  }
  if (surf != nullptr) {
    surf->set_backgrounded(backgrounded == YES);
  }
}

- (uint64_t)presentedFrames {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    surf = _state->surface;
  }
  return surf != nullptr ? surf->presented() : 0ULL;
}

- (BOOL)usingMetalSurface {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    surf = _state->surface;
  }
  return (surf != nullptr && surf->using_metal()) ? YES : NO;
}

- (BOOL)hdrEdrActive {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    surf = _state->surface;
  }
  return (surf != nullptr && surf->hdr_edr_active()) ? YES : NO;
}

- (float)edrHeadroom {
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surf;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    surf = _state->surface;
  }
  return surf != nullptr ? surf->display_edr_headroom() : 1.0F;
}

- (NSArray<YACutStageMetric*>*)metricsSnapshot {
  std::shared_ptr<yacut::ios_sdk::HudMetricsSink> sink;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    sink = _state->metrics_sink;
  }
  if (sink == nullptr) {
    return @[];
  }
  const auto items = sink->latest();
  NSMutableArray<YACutStageMetric*>* out = [NSMutableArray arrayWithCapacity:items.size()];
  for (const auto& m : items) {
    [out addObject:[[YACutStageMetric alloc] initWithName:yacut::ios_sdk::to_nsstring(m.name)
                                                    count:m.count
                                                    p50Ms:m.p50_ms
                                                    p95Ms:m.p95_ms
                                             presentP50Ms:m.present_p50_ms
                                               hasPresent:m.has_present ? YES : NO]];
  }
  return out;
}

@end
