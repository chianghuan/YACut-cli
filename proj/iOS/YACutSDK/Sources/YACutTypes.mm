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
