// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>
#import <YACut/YACutTypes.h>

NS_ASSUME_NONNULL_BEGIN

/// 预览播放控制面配置（对应 C++ `PlayerConfig` + `IosSurfaceConfig`）。
@interface YACutPlayerConfig : NSObject
/// 可选帧率覆写；fpsNum == 0 时沿用 Editor 帧率。
@property(nonatomic, assign) uint32_t fpsNum;
@property(nonatomic, assign) uint32_t fpsDen;
@property(nonatomic, assign) YACutFillMode fillMode;
/// 预览渲染倍率 (0, 1]，默认 1.0。
@property(nonatomic, assign) float previewScale;
/// 是否启用 iOS AudioQueue 音频输出，默认 YES。
@property(nonatomic, assign) BOOL enableAudio;
/// 音频设备打开失败时自动降级为静音播放，默认 YES。
@property(nonatomic, assign) BOOL allowSilentAudioFallback;
/// iOS 16+ 支持 EDR 屏幕时启用 HDR 直通呈现，默认 YES。
@property(nonatomic, assign) BOOL enableHDREDR;
@end

/// 播放器只读状态快照（对应 C++ `core::TransportSnapshot`）。
@interface YACutTransportSnapshot : NSObject
@property(nonatomic, assign, readonly) YACutTransportState state;
@property(nonatomic, assign, readonly) double playheadMs;
@property(nonatomic, assign, readonly) double durationMs;
@property(nonatomic, assign, readonly) double progress;
@property(nonatomic, assign, readonly) double speed;
@property(nonatomic, assign, readonly) uint64_t epoch;
@end

typedef void (^YACutPlayerProgressHandler)(YACutTransportSnapshot* snapshot);

/// 控制面 1：实时预览播放器（生命周期与所属 `YACutEditor` 绑定，跨 retarget 引用永不悬空）。
@interface YACutPlayer : NSObject

- (instancetype)init NS_UNAVAILABLE;

- (BOOL)prepareAtMs:(double)ms waitReady:(BOOL)waitReady error:(NSError* _Nullable* _Nullable)error;
- (BOOL)playWithError:(NSError* _Nullable* _Nullable)error;
- (BOOL)pauseWithError:(NSError* _Nullable* _Nullable)error;
- (BOOL)stopWithError:(NSError* _Nullable* _Nullable)error;
- (BOOL)seekToMs:(double)ms error:(NSError* _Nullable* _Nullable)error;

- (BOOL)beginScrubWithError:(NSError* _Nullable* _Nullable)error;
- (BOOL)scrubToMs:(double)ms
         accuracy:(YACutScrubAccuracy)accuracy
            error:(NSError* _Nullable* _Nullable)error;
- (BOOL)endScrubAtMs:(double)finalMs
    hasFinalPosition:(BOOL)hasFinalPosition
               error:(NSError* _Nullable* _Nullable)error;

- (BOOL)setLoopEnabled:(BOOL)enabled error:(NSError* _Nullable* _Nullable)error;
- (BOOL)setVolume:(float)volume error:(NSError* _Nullable* _Nullable)error;
- (BOOL)setMuted:(BOOL)muted error:(NSError* _Nullable* _Nullable)error;

/// 注册或清除播放进度回调（在主队列异步派发）。
- (void)setProgressHandler:(nullable YACutPlayerProgressHandler)handler;

@property(nonatomic, strong, readonly) YACutTransportSnapshot* snapshot;
@property(nonatomic, assign, readonly) BOOL loopEnabled;
@property(nonatomic, assign, readonly) double durationMs;
@property(nonatomic, assign, readonly) BOOL active;
@property(nonatomic, assign, readonly) BOOL silentAudioFallback;

@end

NS_ASSUME_NONNULL_END
