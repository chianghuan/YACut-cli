// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSUInteger, YACutMediaKind) {
  YACutMediaKindUnknown = 0,
  YACutMediaKindVideo = 1,
  YACutMediaKindAudio = 2,
  YACutMediaKindImage = 3,
};

@interface YACutVideoStreamInfo : NSObject
@property(nonatomic, assign, readonly) uint32_t streamIndex;
@property(nonatomic, assign, readonly) uint32_t width;
@property(nonatomic, assign, readonly) uint32_t height;
@property(nonatomic, assign, readonly) int32_t rotationCW;
@property(nonatomic, assign, readonly) BOOL flipHorizontal;
@property(nonatomic, assign, readonly) uint32_t displayWidth;
@property(nonatomic, assign, readonly) uint32_t displayHeight;
@property(nonatomic, assign, readonly) double fps;
@property(nonatomic, copy, readonly) NSString* codecName;
@property(nonatomic, copy, readonly) NSString* pixelFormat;
@property(nonatomic, assign, readonly) uint64_t bitrateBps;
@property(nonatomic, assign, readonly) BOOL hasAlpha;
@property(nonatomic, assign, readonly) BOOL isHDR;
@end

@interface YACutAudioStreamInfo : NSObject
@property(nonatomic, assign, readonly) uint32_t streamIndex;
@property(nonatomic, assign, readonly) uint32_t sampleRate;
@property(nonatomic, assign, readonly) uint32_t channelCount;
@property(nonatomic, copy, readonly) NSString* codecName;
@property(nonatomic, copy, readonly) NSString* language;
@property(nonatomic, copy, readonly) NSString* title;
@property(nonatomic, assign, readonly) BOOL isDefault;
@property(nonatomic, assign, readonly) uint64_t bitrateBps;
@property(nonatomic, assign, readonly) double durationMs;
@end

@interface YACutSubtitleStreamInfo : NSObject
@property(nonatomic, assign, readonly) uint32_t streamIndex;
@property(nonatomic, copy, readonly) NSString* codecName;
@property(nonatomic, copy, readonly) NSString* language;
@property(nonatomic, copy, readonly) NSString* title;
@property(nonatomic, assign, readonly) BOOL isDefault;
@end

@interface YACutMediaProbeResult : NSObject
@property(nonatomic, assign, readonly) YACutMediaKind kind;
@property(nonatomic, copy, readonly) NSString* containerFormat;
@property(nonatomic, assign, readonly) uint64_t fileSizeBytes;
@property(nonatomic, assign, readonly) uint64_t bitrateBps;
/// 旋转与 SAR 还原后的展示宽（纯音频为 0）。
@property(nonatomic, assign, readonly) uint32_t width;
/// 旋转与 SAR 还原后的展示高（纯音频为 0）。
@property(nonatomic, assign, readonly) uint32_t height;
/// 媒体总时长（毫秒，静态图片为 0）。
@property(nonatomic, assign, readonly) double durationMs;
@property(nonatomic, assign, readonly) BOOL hasVideo;
@property(nonatomic, assign, readonly) BOOL hasAudio;
@property(nonatomic, assign, readonly) BOOL hasSubtitles;
@property(nonatomic, strong, readonly, nullable) YACutVideoStreamInfo* video;
@property(nonatomic, strong, readonly, nullable) YACutAudioStreamInfo* audio;
@property(nonatomic, copy, readonly) NSArray<YACutAudioStreamInfo*>* audioStreams;
@property(nonatomic, copy, readonly) NSArray<YACutSubtitleStreamInfo*>* subtitleStreams;
@end

/// 媒体元数据探测工具（对应 C++ `yacut::editor::probe_media`，并兼容 Apple ImageIO 静态图片格式如 HEIC）。
@interface YACutMediaProbe : NSObject
+ (nullable YACutMediaProbeResult*)probeFileAtPath:(NSString*)path
                                             error:(NSError* _Nullable* _Nullable)error;
@end

NS_ASSUME_NONNULL_END
