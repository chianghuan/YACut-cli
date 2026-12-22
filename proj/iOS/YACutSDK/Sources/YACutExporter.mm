// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutInternal.h"

#include "yacut/editor/presets.hpp"

@interface YACutExportPresetInfo ()
@property(nonatomic, copy, readwrite) NSString* name;
@property(nonatomic, copy, readwrite) NSString* group;
@property(nonatomic, copy, readwrite) NSString* presetDescription;
@property(nonatomic, assign, readwrite) BOOL hasTargetLUFS;
@property(nonatomic, assign, readwrite) float targetLUFS;
@end

@implementation YACutExportPresetInfo
@end

@implementation YACutExportConfig

- (instancetype)init {
  self = [super init];
  if (self != nil) {
    _outputPath = @"";
    _fpsNum = 0;
    _fpsDen = 1;
    _fastStart = YES;
  }
  return self;
}

+ (instancetype)configWithOutputPath:(NSString*)outputPath {
  YACutExportConfig* cfg = [[YACutExportConfig alloc] init];
  cfg.outputPath = outputPath;
  return cfg;
}

+ (instancetype)configWithPresetName:(NSString*)presetName outputPath:(NSString*)outputPath {
  YACutExportConfig* cfg = [[YACutExportConfig alloc] init];
  cfg.presetName = presetName;
  cfg.outputPath = outputPath;
  return cfg;
}

+ (NSArray<YACutExportPresetInfo*>*)availablePresets {
  const auto span = yacut::editor::list_export_presets();
  NSMutableArray<YACutExportPresetInfo*>* out = [NSMutableArray arrayWithCapacity:span.size()];
  for (const auto& info : span) {
    YACutExportPresetInfo* item = [[YACutExportPresetInfo alloc] init];
    item.name = yacut::ios_sdk::to_nsstring(info.name);
    item.group = yacut::ios_sdk::to_nsstring(info.group);
    item.presetDescription = yacut::ios_sdk::to_nsstring(info.description);
    item.hasTargetLUFS = info.target_lufs.has_value() ? YES : NO;
    item.targetLUFS = info.target_lufs.value_or(0.0F);
    [out addObject:item];
  }
  return out;
}

@end

@implementation YACutExportSnapshot

- (instancetype)initWithCppSnapshot:(const yacut::editor::ExportSnapshot&)snap {
  self = [super init];
  if (self != nil) {
    switch (snap.state) {
      case yacut::editor::ExportState::idle:
        _state = YACutExportStateIdle;
        break;
      case yacut::editor::ExportState::running:
        _state = YACutExportStateRunning;
        break;
      case yacut::editor::ExportState::completed:
        _state = YACutExportStateCompleted;
        break;
      case yacut::editor::ExportState::cancelled:
        _state = YACutExportStateCancelled;
        break;
      case yacut::editor::ExportState::failed:
        _state = YACutExportStateFailed;
        break;
      case yacut::editor::ExportState::paused:
        _state = YACutExportStatePaused;
        break;
    }
    _committedFrames = snap.committed_frames;
    _totalFrames = snap.total_frames;
    _bytesWritten = snap.bytes_written;
    _exportedMs = yacut::ios_sdk::ns_to_ms(snap.exported_pts);
    _exportDurationMs = yacut::ios_sdk::ns_to_ms(snap.export_duration);
    _draftDurationMs = yacut::ios_sdk::ns_to_ms(snap.draft_duration);
    _progress = snap.progress;
    _activeVideoBackend = yacut::ios_sdk::to_nsstring(snap.active_video_backend);
    _activeAudioBackend = yacut::ios_sdk::to_nsstring(snap.active_audio_backend);
    if (!snap.error.ok()) {
      _error = yacut::ios_sdk::make_error(snap.error.error());
    }
  }
  return self;
}

@end

@implementation YACutExportCheckpoint {
  yacut::editor::ExportCheckpoint _checkpoint;
}

- (instancetype)initWithCppCheckpoint:(yacut::editor::ExportCheckpoint)checkpoint {
  self = [super init];
  if (self != nil) {
    _checkpoint = std::move(checkpoint);
  }
  return self;
}

- (const yacut::editor::ExportCheckpoint&)cppCheckpoint {
  return _checkpoint;
}

- (uint32_t)schemaVersion {
  return _checkpoint.schema_version;
}

- (NSString*)outputPath {
  return yacut::ios_sdk::to_nsstring(_checkpoint.output_path);
}

- (NSString*)stagingDir {
  return yacut::ios_sdk::to_nsstring(_checkpoint.staging_dir);
}

- (NSString*)draftFingerprint {
  return yacut::ios_sdk::to_nsstring(_checkpoint.draft_fingerprint);
}

- (uint64_t)nextVideoFrameIndex {
  return _checkpoint.next_video_frame_index;
}

- (uint64_t)totalVideoFrames {
  return _checkpoint.total_video_frames;
}

- (int64_t)nextAudioSample {
  return _checkpoint.next_audio_sample;
}

- (uint64_t)audioPcmFrames {
  return _checkpoint.audio_pcm_frames;
}

- (BOOL)hasMeasuredLUFS {
  return _checkpoint.measured_lufs.has_value() ? YES : NO;
}

- (double)measuredLUFS {
  return _checkpoint.measured_lufs.value_or(0.0);
}

- (NSArray<NSString*>*)segmentPaths {
  NSMutableArray<NSString*>* out =
      [NSMutableArray arrayWithCapacity:_checkpoint.segment_paths.size()];
  for (const std::string& p : _checkpoint.segment_paths) {
    [out addObject:yacut::ios_sdk::to_nsstring(p)];
  }
  return out;
}

- (double)exportInMs {
  return yacut::ios_sdk::ns_to_ms(_checkpoint.export_in);
}

- (double)exportOutMs {
  return yacut::ios_sdk::ns_to_ms(_checkpoint.export_out);
}

- (BOOL)valid {
  return _checkpoint.valid() ? YES : NO;
}

- (NSString*)toJSON {
  return yacut::ios_sdk::to_nsstring(_checkpoint.to_json());
}

+ (nullable instancetype)checkpointFromJSON:(NSString*)json
                                      error:(NSError* _Nullable* _Nullable)error {
  if (json == nil || json.length == 0) {
    yacut::ios_sdk::fill_error(yacut::core::ErrorCode::invalid_argument, error,
                               @"导出断点 JSON 为空");
    return nil;
  }
  auto parsed = yacut::editor::ExportCheckpoint::from_json(std::string_view(json.UTF8String));
  if (!parsed) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(parsed.error());
    }
    return nil;
  }
  return [[YACutExportCheckpoint alloc] initWithCppCheckpoint:std::move(parsed.value())];
}

@end

@implementation YACutExporter {
  std::shared_ptr<yacut::ios_sdk::EditorState> _state;
}

- (instancetype)initWithEditorState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state {
  self = [super init];
  if (self != nil) {
    _state = std::move(state);
  }
  return self;
}

- (void)setProgressHandler:(nullable YACutExportProgressHandler)handler {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return;
  }
  if (handler == nil) {
    _state->editor->exporter().set_progress_callback({});
    return;
  }
  YACutExportProgressHandler copied = [handler copy];
  _state->editor->exporter().set_progress_callback(
      [copied](const yacut::editor::ExportSnapshot& snap) {
        YACutExportSnapshot* objc_snap = [[YACutExportSnapshot alloc] initWithCppSnapshot:snap];
        dispatch_async(dispatch_get_main_queue(), ^{
          copied(objc_snap);
        });
      });
}

- (BOOL)startWithProgressHandler:(nullable YACutExportProgressHandler)progressHandler
                           error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::YACutExporter::ProgressCallback cb;
  if (progressHandler != nil) {
    YACutExportProgressHandler copied = [progressHandler copy];
    cb = [copied](const yacut::editor::ExportSnapshot& snap) {
      YACutExportSnapshot* objc_snap = [[YACutExportSnapshot alloc] initWithCppSnapshot:snap];
      dispatch_async(dispatch_get_main_queue(), ^{
        copied(objc_snap);
      });
    };
  }
  return yacut::ios_sdk::fill_error(_state->editor->exporter().start(std::move(cb)), error);
}

- (BOOL)cancelWithError:(NSError* _Nullable* _Nullable)error {
  // cancel() 允许在 wait() 期间并发调用，不阻塞于长锁；直接通过受保护的 editor 指针调用。
  std::shared_ptr<yacut::ios_sdk::EditorState> state_guard = _state;
  yacut::editor::YACutEditor* raw_editor = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_guard->mutex);
    raw_editor = state_guard->editor.get();
  }
  if (raw_editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(raw_editor->exporter().cancel(), error);
}

- (nullable YACutExportCheckpoint*)pauseAndCheckpointWithError:
    (NSError* _Nullable* _Nullable)error {
  // pause_and_checkpoint() 会排空在途帧并封口分段，避免长期持有 EditorState::mutex。
  std::shared_ptr<yacut::ios_sdk::EditorState> state_guard = _state;
  yacut::editor::YACutEditor* raw_editor = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_guard->mutex);
    raw_editor = state_guard->editor.get();
  }
  if (raw_editor == nullptr) {
    yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
    return nil;
  }
  auto cp = raw_editor->exporter().pause_and_checkpoint();
  if (!cp) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(cp.error());
    }
    return nil;
  }
  return [[YACutExportCheckpoint alloc] initWithCppCheckpoint:std::move(cp.value())];
}

- (BOOL)startFromCheckpoint:(YACutExportCheckpoint*)checkpoint
            progressHandler:(nullable YACutExportProgressHandler)progressHandler
                      error:(NSError* _Nullable* _Nullable)error {
  if (checkpoint == nil) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::invalid_argument, error,
                                      @"导出断点为空");
  }
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::YACutExporter::ProgressCallback cb;
  if (progressHandler != nil) {
    YACutExportProgressHandler copied = [progressHandler copy];
    cb = [copied](const yacut::editor::ExportSnapshot& snap) {
      YACutExportSnapshot* objc_snap = [[YACutExportSnapshot alloc] initWithCppSnapshot:snap];
      dispatch_async(dispatch_get_main_queue(), ^{
        copied(objc_snap);
      });
    };
  }
  return yacut::ios_sdk::fill_error(
      _state->editor->exporter().start_from_checkpoint(checkpoint.cppCheckpoint, std::move(cb)),
      error);
}

+ (void)discardCheckpoint:(YACutExportCheckpoint*)checkpoint {
  if (checkpoint != nil) {
    yacut::editor::YACutExporter::discard_checkpoint(checkpoint.cppCheckpoint);
  }
}

- (BOOL)waitWithError:(NSError* _Nullable* _Nullable)error {
  std::shared_ptr<yacut::ios_sdk::EditorState> state_guard = _state;
  yacut::editor::YACutEditor* raw_editor = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_guard->mutex);
    raw_editor = state_guard->editor.get();
  }
  if (raw_editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(raw_editor->exporter().wait(), error);
}

- (YACutExportSnapshot*)snapshot {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return [[YACutExportSnapshot alloc] initWithCppSnapshot:yacut::editor::ExportSnapshot{}];
  }
  return [[YACutExportSnapshot alloc] initWithCppSnapshot:_state->editor->exporter().snapshot()];
}

- (BOOL)active {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->exporter().active()) ? YES : NO;
}

- (BOOL)running {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->exporter().running()) ? YES : NO;
}

@end
