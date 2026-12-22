// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutInternal.h"

NSErrorDomain const YACutErrorDomain = @"com.yacut.sdk.error";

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

@implementation YACutRuntimeEvent

- (instancetype)initWithCppEvent:(const yacut::editor::RuntimeEvent&)event {
  self = [super init];
  if (self != nil) {
    switch (event.kind) {
      case yacut::editor::RuntimeEventKind::surface_lost:
        _kind = YACutRuntimeEventKindSurfaceLost;
        break;
      case yacut::editor::RuntimeEventKind::device_lost:
        _kind = YACutRuntimeEventKindDeviceLost;
        break;
      case yacut::editor::RuntimeEventKind::audio_fallback_silent:
        _kind = YACutRuntimeEventKindAudioFallbackSilent;
        break;
      case yacut::editor::RuntimeEventKind::audio_recovered:
        _kind = YACutRuntimeEventKindAudioRecovered;
        break;
      case yacut::editor::RuntimeEventKind::export_suspended:
        _kind = YACutRuntimeEventKindExportSuspended;
        break;
    }
    if (!event.status.ok()) {
      _error = yacut::ios_sdk::make_error(event.status.error());
    }
  }
  return self;
}

@end
