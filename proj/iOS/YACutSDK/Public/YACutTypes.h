// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

FOUNDATION_EXPORT NSErrorDomain const YACutErrorDomain;

typedef NS_ENUM(NSInteger, YACutErrorCode) {
  YACutErrorCodeOK = 0,
  YACutErrorCodeInvalidArgument = 1,
  YACutErrorCodeNotFound = 2,
  YACutErrorCodeNotReady = 3,
  YACutErrorCodeCancelled = 4,
  YACutErrorCodeParseError = 5,
  YACutErrorCodeContainerOpenFailed = 6,
  YACutErrorCodeDecodeFailed = 7,
  YACutErrorCodeRenderFailed = 8,
  YACutErrorCodeEncodeFailed = 9,
  YACutErrorCodeMuxFailed = 10,
  YACutErrorCodeAudioFailed = 11,
  YACutErrorCodeIOFailed = 12,
  YACutErrorCodeUnsupported = 13,
  YACutErrorCodeInternal = 14,
  YACutErrorCodeSessionInvalidated = 15,
  YACutErrorCodeSurfaceLost = 16,
  YACutErrorCodeDeviceLost = 17,
};

typedef NS_ENUM(NSUInteger, YACutFillMode) {
  YACutFillModeAspectFit = 0,
  YACutFillModeAspectFill = 1,
  YACutFillModeStretch = 2,
};

typedef NS_ENUM(NSUInteger, YACutWorkingPrecision) {
  YACutWorkingPrecisionAutoDetect = 0,
  YACutWorkingPrecisionBit8 = 1,
  YACutWorkingPrecisionFloat16 = 2,
};

typedef NS_ENUM(NSUInteger, YACutWorkingColorSpace) {
  YACutWorkingColorSpaceBT709SDR = 0,
  YACutWorkingColorSpaceDisplayP3 = 1,
  YACutWorkingColorSpaceBT2020HDR = 2,
  YACutWorkingColorSpaceACEScg = 3,
};

typedef NS_ENUM(NSUInteger, YACutEditorTarget) {
  YACutEditorTargetNone = 0,
  YACutEditorTargetPlayer = 1,
  YACutEditorTargetExporter = 2,
  YACutEditorTargetGrabber = 3,
};

typedef NS_ENUM(NSUInteger, YACutTransportState) {
  YACutTransportStateStopped = 0,
  YACutTransportStatePlaying = 1,
  YACutTransportStatePaused = 2,
};

typedef NS_ENUM(NSUInteger, YACutScrubAccuracy) {
  YACutScrubAccuracyAutoVelocity = 0,
  YACutScrubAccuracyExact = 1,
  YACutScrubAccuracyKeyframe = 2,
};

typedef NS_ENUM(NSUInteger, YACutExportState) {
  YACutExportStateIdle = 0,
  YACutExportStateRunning = 1,
  YACutExportStateCompleted = 2,
  YACutExportStateCancelled = 3,
  YACutExportStateFailed = 4,
  YACutExportStatePaused = 5,
};

typedef NS_ENUM(NSUInteger, YACutSuspendLevel) {
  /// 轻挂起：停播放泵、停音频、解绑 Surface、裁剪瞬态 GPU 缓存；保留热解码管线便于回前台快速恢复。
  YACutSuspendLevelLight = 0,
  /// 深挂起：记录播头书签与播放意图后释放全部解码器/GPU 渲染器与缓存池，最低内存防系统强杀。
  YACutSuspendLevelDeep = 1,
};

typedef NS_ENUM(NSUInteger, YACutRuntimeEventKind) {
  YACutRuntimeEventKindSurfaceLost = 0,
  YACutRuntimeEventKindDeviceLost = 1,
  YACutRuntimeEventKindAudioFallbackSilent = 2,
  YACutRuntimeEventKindAudioRecovered = 3,
  YACutRuntimeEventKindExportSuspended = 4,
};

/// 引擎运行时生命周期/故障事件（在主队列异步派发）。
@interface YACutRuntimeEvent : NSObject
@property(nonatomic, assign, readonly) YACutRuntimeEventKind kind;
@property(nonatomic, strong, readonly, nullable) NSError* error;
@end

typedef void (^YACutRuntimeEventHandler)(YACutRuntimeEvent* event);

typedef NS_ENUM(NSUInteger, YACutImageEncodeFormat) {
  YACutImageEncodeFormatPNG = 0,
  YACutImageEncodeFormatJPEG = 1,
  YACutImageEncodeFormatBMP = 2,
  YACutImageEncodeFormatWebP = 3,
};

/// 单个管线阶段最近 1s 窗口的性能指标快照（毫秒）。
@interface YACutStageMetric : NSObject
@property(nonatomic, copy, readonly) NSString* name;
@property(nonatomic, assign, readonly) NSUInteger count;
@property(nonatomic, assign, readonly) double p50Ms;
@property(nonatomic, assign, readonly) double p95Ms;
@property(nonatomic, assign, readonly) double presentP50Ms;
@property(nonatomic, assign, readonly) BOOL hasPresent;
@end

NS_ASSUME_NONNULL_END
