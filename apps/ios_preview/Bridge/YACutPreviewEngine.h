// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>

NS_ASSUME_NONNULL_BEGIN

/// 单个阶段最近 1s 窗口的性能指标快照（毫秒）。
@interface YACutStageMetric : NSObject
@property(nonatomic, copy, readonly) NSString* name;
@property(nonatomic, assign, readonly) NSUInteger count;
@property(nonatomic, assign, readonly) double p50Ms;
@property(nonatomic, assign, readonly) double p95Ms;
@property(nonatomic, assign, readonly) double presentP50Ms;
@property(nonatomic, assign, readonly) BOOL hasPresent;
@end

/// 播放器实时状态快照（供 SwiftUI 轮询刷新 UI）。
@interface YACutPreviewSnapshot : NSObject
@property(nonatomic, assign, readonly) double playheadMs;
@property(nonatomic, assign, readonly) double durationMs;
@property(nonatomic, assign, readonly) double progress;
@property(nonatomic, assign, readonly) BOOL isPlaying;
@property(nonatomic, assign, readonly) BOOL isLooping;
@property(nonatomic, assign, readonly) BOOL isMuted;
@property(nonatomic, assign, readonly) float volume;
@property(nonatomic, assign, readonly) NSInteger canvasWidth;
@property(nonatomic, assign, readonly) NSInteger canvasHeight;
@property(nonatomic, assign, readonly) NSInteger fps;
@property(nonatomic, assign, readonly) uint64_t presentedFrames;
@property(nonatomic, assign, readonly) int64_t lastSeekUs;
@property(nonatomic, assign, readonly) BOOL usingMetal;
@property(nonatomic, assign, readonly) BOOL hdrEdrActive;
@property(nonatomic, assign, readonly) float edrHeadroom;
@property(nonatomic, copy, readonly) NSString* backendSummary;
@property(nonatomic, copy, readonly) NSString* formattedTimecode;
@property(nonatomic, copy, readonly) NSArray<YACutStageMetric*>* metrics;
@end

/// iOS 预览引擎桥接控制器：在 Objective-C++ 内隔离 C++20 协程引擎，
/// 对 SwiftUI 提供线程安全、主线程友好的播控 / Scrub / 导出接口。
@interface YACutPreviewEngine : NSObject

- (instancetype)init;

/// 绑定宿主 UIView 持有的 CAMetalLayer 与当前像素尺寸。
- (void)attachMetalLayer:(CAMetalLayer*)layer
           drawableWidth:(uint32_t)widthPx
          drawableHeight:(uint32_t)heightPx;

/// 更新视口像素尺寸（视图布局/旋转变化时调用）。
- (void)updateDrawableWidth:(uint32_t)widthPx height:(uint32_t)heightPx;

/// 加载草稿 JSON 文件或任意本地音视频/图片路径，自动预呈首帧（消除黑屏）。
/// 返回 nil 表示成功，否则返回中文错误说明。
- (nullable NSString*)loadFileAtPath:(NSString*)path
                            autoPlay:(BOOL)autoPlay
                            warnings:(NSArray<NSString*>* _Nullable* _Nullable)outWarnings;

- (void)play;
- (void)pause;
- (void)togglePlayPause;
- (void)stopAndRewind;
- (void)seekToMs:(double)ms;
- (void)stepByMs:(double)deltaMs;

- (void)beginScrubAtFraction:(double)fraction;
- (void)scrubToFraction:(double)fraction;
- (void)endScrubAtFraction:(double)fraction;

- (void)setLoopEnabled:(BOOL)enabled;
- (void)setMuted:(BOOL)muted;
- (void)setVolume:(float)volume;
- (void)setFillModeAspectFill:(BOOL)aspectFill;
- (void)setBackgrounded:(BOOL)backgrounded;

- (YACutPreviewSnapshot*)snapshot;

/// 后台导出当前草稿为 MP4；回调均切回主队列触发。
- (BOOL)startExportToPath:(NSString*)outputPath
               presetName:(NSString*)presetName
                 progress:(void (^)(double progress))progressHandler
               completion:(void (^)(BOOL success, NSString* _Nullable errorMessage))completion;
- (void)cancelExport;
- (BOOL)isExporting;

/// 主动释放播放器与表面资源。
- (void)shutdown;

@end

NS_ASSUME_NONNULL_END
