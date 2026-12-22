// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutInternal.h"

@implementation YACutPlayerConfig
- (instancetype)init {
  self = [super init];
  if (self != nil) {
    _fpsNum = 0;
    _fpsDen = 1;
    _fillMode = YACutFillModeAspectFit;
    _previewScale = 1.0F;
    _enableAudio = YES;
    _allowSilentAudioFallback = YES;
    _enableHDREDR = YES;
  }
  return self;
}
@end

@implementation YACutTransportSnapshot
- (instancetype)initWithCppSnapshot:(const yacut::core::TransportSnapshot&)snap {
  self = [super init];
  if (self != nil) {
    switch (snap.state) {
      case yacut::core::TransportState::playing:
        _state = YACutTransportStatePlaying;
        break;
      case yacut::core::TransportState::paused:
        _state = YACutTransportStatePaused;
        break;
      case yacut::core::TransportState::stopped:
        _state = YACutTransportStateStopped;
        break;
    }
    _playheadMs = yacut::ios_sdk::ns_to_ms(snap.playhead);
    _durationMs = yacut::ios_sdk::ns_to_ms(snap.duration);
    _progress = snap.progress;
    _speed = snap.speed;
    _epoch = snap.epoch;
  }
  return self;
}
@end

@implementation YACutPlayer {
  std::shared_ptr<yacut::ios_sdk::EditorState> _state;
}

- (instancetype)initWithEditorState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state {
  self = [super init];
  if (self != nil) {
    _state = std::move(state);
  }
  return self;
}

- (BOOL)prepareAtMs:(double)ms waitReady:(BOOL)waitReady error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::PrepareOptions opts{};
  if (ms >= 0.0) {
    opts.position = yacut::ios_sdk::ms_to_ns(ms);
  }
  opts.wait_ready = (waitReady == YES);
  return yacut::ios_sdk::fill_error(_state->editor->player().prepare(opts), error);
}

- (BOOL)playWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().play(), error);
}

- (BOOL)pauseWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().pause(), error);
}

- (BOOL)stopWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().stop(), error);
}

- (BOOL)seekToMs:(double)ms error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  const auto clamped = std::max(0.0, ms);
  return yacut::ios_sdk::fill_error(_state->editor->player().seek(yacut::ios_sdk::ms_to_ns(clamped)),
                                    error);
}

- (BOOL)beginScrubWithError:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().begin_scrub(), error);
}

- (BOOL)scrubToMs:(double)ms
         accuracy:(YACutScrubAccuracy)accuracy
            error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::ScrubOptions opts{};
  switch (accuracy) {
    case YACutScrubAccuracyExact:
      opts.accuracy = yacut::editor::ScrubAccuracy::exact;
      break;
    case YACutScrubAccuracyKeyframe:
      opts.accuracy = yacut::editor::ScrubAccuracy::keyframe;
      break;
    case YACutScrubAccuracyAutoVelocity:
      opts.accuracy = yacut::editor::ScrubAccuracy::auto_velocity;
      break;
  }
  const auto clamped = std::max(0.0, ms);
  return yacut::ios_sdk::fill_error(
      _state->editor->player().scrub_to(yacut::ios_sdk::ms_to_ns(clamped), opts), error);
}

- (BOOL)endScrubAtMs:(double)finalMs
    hasFinalPosition:(BOOL)hasFinalPosition
               error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  std::optional<std::chrono::nanoseconds> final_pos;
  if (hasFinalPosition) {
    final_pos = yacut::ios_sdk::ms_to_ns(std::max(0.0, finalMs));
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().end_scrub(final_pos), error);
}

- (BOOL)setLoopEnabled:(BOOL)enabled error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().set_loop(enabled == YES), error);
}

- (BOOL)setVolume:(float)volume error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().set_volume(volume), error);
}

- (BOOL)setMuted:(BOOL)muted error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(_state->editor->player().set_mute(muted == YES), error);
}

- (void)setProgressHandler:(nullable YACutPlayerProgressHandler)handler {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return;
  }
  if (handler == nil) {
    _state->editor->player().set_progress_callback({});
    return;
  }
  YACutPlayerProgressHandler copied = [handler copy];
  _state->editor->player().set_progress_callback(
      [copied](const yacut::core::TransportSnapshot& snap) {
        YACutTransportSnapshot* objc_snap = [[YACutTransportSnapshot alloc] initWithCppSnapshot:snap];
        dispatch_async(dispatch_get_main_queue(), ^{
          copied(objc_snap);
        });
      });
}

- (YACutTransportSnapshot*)snapshot {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return [[YACutTransportSnapshot alloc] initWithCppSnapshot:yacut::core::TransportSnapshot{}];
  }
  return [[YACutTransportSnapshot alloc] initWithCppSnapshot:_state->editor->player().snapshot()];
}

- (BOOL)loopEnabled {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->player().loop_enabled()) ? YES : NO;
}

- (double)durationMs {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return _state->editor != nullptr ? yacut::ios_sdk::ns_to_ms(_state->editor->player().duration())
                                   : 0.0;
}

- (BOOL)active {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->player().active()) ? YES : NO;
}

- (BOOL)silentAudioFallback {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->player().silent_audio_fallback()) ? YES : NO;
}

@end
