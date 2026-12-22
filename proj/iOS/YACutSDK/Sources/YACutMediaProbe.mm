// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutInternal.h"

#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>

#include "yacut/editor/media_probe.hpp"

@interface YACutVideoStreamInfo ()
@property(nonatomic, assign, readwrite) uint32_t streamIndex;
@property(nonatomic, assign, readwrite) uint32_t width;
@property(nonatomic, assign, readwrite) uint32_t height;
@property(nonatomic, assign, readwrite) int32_t rotationCW;
@property(nonatomic, assign, readwrite) BOOL flipHorizontal;
@property(nonatomic, assign, readwrite) uint32_t displayWidth;
@property(nonatomic, assign, readwrite) uint32_t displayHeight;
@property(nonatomic, assign, readwrite) double fps;
@property(nonatomic, copy, readwrite) NSString* codecName;
@property(nonatomic, copy, readwrite) NSString* pixelFormat;
@property(nonatomic, assign, readwrite) uint64_t bitrateBps;
@property(nonatomic, assign, readwrite) BOOL hasAlpha;
@property(nonatomic, assign, readwrite) BOOL isHDR;
@end

@implementation YACutVideoStreamInfo
@end

@interface YACutAudioStreamInfo ()
@property(nonatomic, assign, readwrite) uint32_t streamIndex;
@property(nonatomic, assign, readwrite) uint32_t sampleRate;
@property(nonatomic, assign, readwrite) uint32_t channelCount;
@property(nonatomic, copy, readwrite) NSString* codecName;
@property(nonatomic, copy, readwrite) NSString* language;
@property(nonatomic, copy, readwrite) NSString* title;
@property(nonatomic, assign, readwrite) BOOL isDefault;
@property(nonatomic, assign, readwrite) uint64_t bitrateBps;
@property(nonatomic, assign, readwrite) double durationMs;
@end

@implementation YACutAudioStreamInfo
@end

@interface YACutSubtitleStreamInfo ()
@property(nonatomic, assign, readwrite) uint32_t streamIndex;
@property(nonatomic, copy, readwrite) NSString* codecName;
@property(nonatomic, copy, readwrite) NSString* language;
@property(nonatomic, copy, readwrite) NSString* title;
@property(nonatomic, assign, readwrite) BOOL isDefault;
@end

@implementation YACutSubtitleStreamInfo
@end

@interface YACutMediaProbeResult ()
@property(nonatomic, assign, readwrite) YACutMediaKind kind;
@property(nonatomic, copy, readwrite) NSString* containerFormat;
@property(nonatomic, assign, readwrite) uint64_t fileSizeBytes;
@property(nonatomic, assign, readwrite) uint64_t bitrateBps;
@property(nonatomic, assign, readwrite) uint32_t width;
@property(nonatomic, assign, readwrite) uint32_t height;
@property(nonatomic, assign, readwrite) double durationMs;
@property(nonatomic, assign, readwrite) BOOL hasVideo;
@property(nonatomic, assign, readwrite) BOOL hasAudio;
@property(nonatomic, assign, readwrite) BOOL hasSubtitles;
@property(nonatomic, strong, readwrite, nullable) YACutVideoStreamInfo* video;
@property(nonatomic, strong, readwrite, nullable) YACutAudioStreamInfo* audio;
@property(nonatomic, copy, readwrite) NSArray<YACutAudioStreamInfo*>* audioStreams;
@property(nonatomic, copy, readwrite) NSArray<YACutSubtitleStreamInfo*>* subtitleStreams;
@end

@implementation YACutMediaProbeResult
@end

namespace {

bool has_image_extension(NSString* path) {
  NSString* ext = path.pathExtension.lowercaseString;
  return [ext isEqualToString:@"jpg"] || [ext isEqualToString:@"jpeg"] ||
         [ext isEqualToString:@"png"] || [ext isEqualToString:@"heic"] ||
         [ext isEqualToString:@"heif"] || [ext isEqualToString:@"webp"] ||
         [ext isEqualToString:@"bmp"] || [ext isEqualToString:@"tif"] ||
         [ext isEqualToString:@"tiff"] || [ext isEqualToString:@"gif"];
}

YACutMediaProbeResult* _Nullable probe_image_via_imageio(NSString* path) {
  NSURL* url = [NSURL fileURLWithPath:path];
  CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
  if (src == nullptr || CGImageSourceGetCount(src) == 0) {
    if (src != nullptr) {
      CFRelease(src);
    }
    return nil;
  }

  uint32_t raw_w = 0;
  uint32_t raw_h = 0;
  uint32_t disp_w = 0;
  uint32_t disp_h = 0;
  int32_t rot_cw = 0;
  BOOL has_alpha = NO;

  CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr);
  if (props != nullptr) {
    NSNumber* pw = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyPixelWidth);
    NSNumber* ph = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
    NSNumber* orient = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyOrientation);
    NSNumber* alpha = (__bridge NSNumber*)CFDictionaryGetValue(props, kCGImagePropertyHasAlpha);
    if (pw != nil && ph != nil && pw.intValue > 0 && ph.intValue > 0) {
      raw_w = static_cast<uint32_t>(pw.intValue);
      raw_h = static_cast<uint32_t>(ph.intValue);
      disp_w = raw_w;
      disp_h = raw_h;
      if (orient != nil && orient.intValue >= 5 && orient.intValue <= 8) {
        std::swap(disp_w, disp_h);
        rot_cw = (orient.intValue == 6 || orient.intValue == 5) ? 90 : 270;
      } else if (orient != nil && (orient.intValue == 3 || orient.intValue == 4)) {
        rot_cw = 180;
      }
    }
    has_alpha = (alpha != nil && alpha.boolValue) ? YES : NO;
    CFRelease(props);
  }
  CFRelease(src);

  if (disp_w == 0 || disp_h == 0) {
    return nil;
  }

  std::error_code ec;
  const auto fsize = std::filesystem::file_size(std::filesystem::path(path.UTF8String), ec);

  YACutVideoStreamInfo* vinfo = [[YACutVideoStreamInfo alloc] init];
  vinfo.streamIndex = 0;
  vinfo.width = raw_w;
  vinfo.height = raw_h;
  vinfo.rotationCW = rot_cw;
  vinfo.displayWidth = disp_w;
  vinfo.displayHeight = disp_h;
  vinfo.fps = 0.0;
  vinfo.codecName = path.pathExtension.lowercaseString ?: @"image";
  vinfo.pixelFormat = @"rgba8";
  vinfo.hasAlpha = has_alpha;
  vinfo.isHDR = NO;

  YACutMediaProbeResult* res = [[YACutMediaProbeResult alloc] init];
  res.kind = YACutMediaKindImage;
  res.containerFormat = path.pathExtension.lowercaseString ?: @"image";
  res.fileSizeBytes = ec ? 0ULL : static_cast<uint64_t>(fsize);
  res.width = disp_w;
  res.height = disp_h;
  res.durationMs = 0.0;
  res.hasVideo = YES;
  res.hasAudio = NO;
  res.hasSubtitles = NO;
  res.video = vinfo;
  res.audioStreams = @[];
  res.subtitleStreams = @[];
  return res;
}

YACutAudioStreamInfo* convert_audio_stream(const yacut::editor::AudioStreamProbe& a) {
  YACutAudioStreamInfo* out = [[YACutAudioStreamInfo alloc] init];
  out.streamIndex = a.stream_index;
  out.sampleRate = a.sample_rate;
  out.channelCount = a.channel_count;
  out.codecName = yacut::ios_sdk::to_nsstring(a.codec_name);
  out.language = yacut::ios_sdk::to_nsstring(a.language);
  out.title = yacut::ios_sdk::to_nsstring(a.title);
  out.isDefault = a.is_default ? YES : NO;
  out.bitrateBps = a.bitrate_bps;
  out.durationMs = yacut::ios_sdk::ns_to_ms(a.duration);
  return out;
}

}  // namespace

@implementation YACutMediaProbe

+ (nullable YACutMediaProbeResult*)probeFileAtPath:(NSString*)path
                                             error:(NSError* _Nullable* _Nullable)error {
  if (path == nil || path.length == 0) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(yacut::core::ErrorCode::invalid_argument, @"文件路径为空");
    }
    return nil;
  }

  // 静态图片（尤其是 Apple 原生 HEIC/HEIF 与带 EXIF 旋转的相册照片）优先通过 ImageIO 精确探测。
  if (has_image_extension(path)) {
    if (YACutMediaProbeResult* img = probe_image_via_imageio(path); img != nil) {
      return img;
    }
  }

  const auto probed = yacut::editor::probe_media(std::string(path.UTF8String));
  if (!probed) {
    if (YACutMediaProbeResult* img = probe_image_via_imageio(path); img != nil) {
      return img;
    }
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(probed.error());
    }
    return nil;
  }

  const yacut::editor::MediaProbe& info = probed.value();
  YACutMediaProbeResult* res = [[YACutMediaProbeResult alloc] init];
  switch (info.kind) {
    case yacut::editor::MediaKind::video:
      res.kind = YACutMediaKindVideo;
      break;
    case yacut::editor::MediaKind::audio:
      res.kind = YACutMediaKindAudio;
      break;
    case yacut::editor::MediaKind::image:
      res.kind = YACutMediaKindImage;
      break;
    default:
      res.kind = YACutMediaKindUnknown;
      break;
  }
  res.containerFormat = yacut::ios_sdk::to_nsstring(info.container_format);
  res.fileSizeBytes = info.file_size_bytes;
  res.bitrateBps = info.bitrate_bps;
  res.width = info.width;
  res.height = info.height;
  res.durationMs = yacut::ios_sdk::ns_to_ms(info.duration);
  res.hasVideo = info.has_video() ? YES : NO;
  res.hasAudio = info.has_audio() ? YES : NO;
  res.hasSubtitles = info.has_subtitles() ? YES : NO;

  if (info.video.has_value()) {
    const auto& v = *info.video;
    YACutVideoStreamInfo* vinfo = [[YACutVideoStreamInfo alloc] init];
    vinfo.streamIndex = v.stream_index;
    vinfo.width = v.width;
    vinfo.height = v.height;
    vinfo.rotationCW = v.rotation_cw;
    vinfo.flipHorizontal = v.flip_horizontal ? YES : NO;
    vinfo.displayWidth = v.display_width;
    vinfo.displayHeight = v.display_height;
    vinfo.fps = (v.fps.num > 0 && v.fps.den > 0)
                    ? static_cast<double>(v.fps.num) / static_cast<double>(v.fps.den)
                    : 0.0;
    vinfo.codecName = yacut::ios_sdk::to_nsstring(v.codec_name);
    vinfo.pixelFormat = yacut::ios_sdk::to_nsstring(v.pixel_format);
    vinfo.bitrateBps = v.bitrate_bps;
    vinfo.hasAlpha = v.has_alpha ? YES : NO;
    vinfo.isHDR = (v.color.transfer == yacut::hal::TransferFunction::pq ||
                   v.color.transfer == yacut::hal::TransferFunction::hlg)
                      ? YES
                      : NO;
    res.video = vinfo;
  }

  if (info.audio.has_value()) {
    res.audio = convert_audio_stream(*info.audio);
  }

  NSMutableArray<YACutAudioStreamInfo*>* astreams =
      [NSMutableArray arrayWithCapacity:info.audio_streams.size()];
  for (const auto& a : info.audio_streams) {
    [astreams addObject:convert_audio_stream(a)];
  }
  res.audioStreams = astreams;

  NSMutableArray<YACutSubtitleStreamInfo*>* sstreams =
      [NSMutableArray arrayWithCapacity:info.subtitle_streams.size()];
  for (const auto& s : info.subtitle_streams) {
    YACutSubtitleStreamInfo* sinfo = [[YACutSubtitleStreamInfo alloc] init];
    sinfo.streamIndex = s.stream_index;
    sinfo.codecName = yacut::ios_sdk::to_nsstring(s.codec_name);
    sinfo.language = yacut::ios_sdk::to_nsstring(s.language);
    sinfo.title = yacut::ios_sdk::to_nsstring(s.title);
    sinfo.isDefault = s.is_default ? YES : NO;
    [sstreams addObject:sinfo];
  }
  res.subtitleStreams = sstreams;

  return res;
}

@end
