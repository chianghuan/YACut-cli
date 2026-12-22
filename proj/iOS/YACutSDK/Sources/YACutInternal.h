// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>

#import "YACutEditor.h"
#import "YACutExporter.h"
#import "YACutGrabber.h"
#import "YACutMediaProbe.h"
#import "YACutPlayer.h"
#import "YACutTypes.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/present_geometry.hpp"
#include "yacut/core/trace/metrics.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/exporter.hpp"
#include "yacut/editor/grabber.hpp"
#include "yacut/editor/player.hpp"
#include "yacut/platform/ios/ios_audio_output.hpp"
#include "yacut/platform/ios/ios_video_surface.hpp"

NS_ASSUME_NONNULL_BEGIN

namespace yacut::ios_sdk {

struct PhaseBucket {
  std::vector<std::int64_t> samples;

  void add(std::int64_t ns) { samples.push_back(ns); }
  bool empty() const noexcept { return samples.empty(); }
  std::size_t count() const noexcept { return samples.size(); }

  std::pair<std::int64_t, std::int64_t> p50_p95_ns() const {
    if (samples.empty()) {
      return {0, 0};
    }
    std::vector<std::int64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    auto pick = [&](double p) -> std::int64_t {
      if (sorted.size() == 1U) {
        return sorted[0];
      }
      const double idx = p * static_cast<double>(sorted.size() - 1U);
      const std::size_t lo = static_cast<std::size_t>(idx);
      const std::size_t hi = std::min(lo + 1U, sorted.size() - 1U);
      const double frac = idx - static_cast<double>(lo);
      return static_cast<std::int64_t>(static_cast<double>(sorted[lo]) * (1.0 - frac) +
                                       static_cast<double>(sorted[hi]) * frac);
    };
    return {pick(0.5), pick(0.95)};
  }
};

struct StageMetricSummary {
  std::string name;
  std::size_t count = 0;
  double p50_ms = 0.0;
  double p95_ms = 0.0;
  double present_p50_ms = 0.0;
  bool has_present = false;
};

class HudMetricsSink final : public yacut::core::MetricsSink {
 public:
  void on_phase(const yacut::core::PhaseSample& sample) override {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto now = std::chrono::steady_clock::now();
    if (!window_start_.has_value()) {
      window_start_ = now;
    } else if (now - *window_start_ >= std::chrono::seconds(1)) {
      snapshot_locked();
      current_.clear();
      window_start_ = now;
    }
    const char* key = nullptr;
    if (sample.phase == yacut::core::WaitPhase::present) {
      key = "present";
    } else if (sample.phase == yacut::core::WaitPhase::wall) {
      key = "wall";
    } else {
      return;
    }
    current_[std::string(sample.node)][key].add(sample.duration.count());
  }

  std::vector<StageMetricSummary> latest() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return last_snapshot_;
  }

  void clear() {
    const std::lock_guard<std::mutex> lock(mu_);
    current_.clear();
    last_snapshot_.clear();
    window_start_.reset();
  }

 private:
  static double ns_to_ms(std::int64_t ns) noexcept {
    return static_cast<double>(ns) / 1'000'000.0;
  }

  void snapshot_locked() {
    std::vector<StageMetricSummary> out;
    out.reserve(current_.size());
    for (const auto& [stage, phases] : current_) {
      StageMetricSummary item;
      item.name = stage;
      if (const auto wit = phases.find("wall"); wit != phases.end() && !wit->second.empty()) {
        auto [p50, p95] = wit->second.p50_p95_ns();
        item.count = wit->second.count();
        item.p50_ms = ns_to_ms(p50);
        item.p95_ms = ns_to_ms(p95);
      }
      if (const auto pit = phases.find("present"); pit != phases.end() && !pit->second.empty()) {
        auto [p50, p95] = pit->second.p50_p95_ns();
        (void)p95;
        item.present_p50_ms = ns_to_ms(p50);
        item.has_present = true;
        if (item.count == 0U) {
          item.count = pit->second.count();
        }
      }
      if (item.count > 0U) {
        out.push_back(std::move(item));
      }
    }
    std::sort(out.begin(), out.end(),
              [](const StageMetricSummary& a, const StageMetricSummary& b) {
                return a.name < b.name;
              });
    last_snapshot_ = std::move(out);
  }

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::unordered_map<std::string, PhaseBucket>> current_;
  std::vector<StageMetricSummary> last_snapshot_;
  std::optional<std::chrono::steady_clock::time_point> window_start_;
};

class LocalFileAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Status open(std::string_view, std::string_view path) override {
    const std::string text(path);
    const std::u8string encoded(text.begin(), text.end());
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::path(encoded), ec) || ec) {
      return yacut::core::ErrorCode::container_open_failed;
    }
    return {};
  }
};

struct EditorState {
  std::mutex mutex;
  std::unique_ptr<yacut::editor::YACutEditor> editor;
  std::shared_ptr<yacut::platform::ios::IosVideoSurface> surface;
  std::shared_ptr<yacut::platform::ios::IosAudioOutput> audio_output;
  std::shared_ptr<HudMetricsSink> metrics_sink;
  std::shared_ptr<yacut::core::Metrics> metrics;
  bool backgrounded = false;
  yacut::core::FillMode last_fill_mode = yacut::core::FillMode::aspect_fit;
  bool last_enable_hdr_edr = true;
  bool last_enable_audio = true;
  yacut::editor::PlayerConfig last_player_config{};

  ~EditorState() {
    std::lock_guard<std::mutex> lock(mutex);
    if (editor != nullptr) {
      static_cast<void>(editor->release_resources());
      editor.reset();
    }
    surface.reset();
    audio_output.reset();
  }
};

inline std::chrono::nanoseconds ms_to_ns(double ms) noexcept {
  return std::chrono::nanoseconds{static_cast<std::int64_t>(ms * 1'000'000.0)};
}

inline double ns_to_ms(std::chrono::nanoseconds ns) noexcept {
  return static_cast<double>(ns.count()) / 1'000'000.0;
}

inline NSString* to_nsstring(std::string_view sv) {
  if (sv.empty()) {
    return @"";
  }
  NSString* s = [[NSString alloc] initWithBytes:sv.data()
                                         length:sv.size()
                                       encoding:NSUTF8StringEncoding];
  return s != nil ? s : @"";
}

inline yacut::core::FillMode to_cpp_fill_mode(YACutFillMode mode) noexcept {
  switch (mode) {
    case YACutFillModeAspectFit:
      return yacut::core::FillMode::aspect_fit;
    case YACutFillModeAspectFill:
      return yacut::core::FillMode::aspect_fill;
    case YACutFillModeStretch:
      return yacut::core::FillMode::stretch;
  }
  return yacut::core::FillMode::aspect_fit;
}

inline YACutErrorCode to_objc_error_code(yacut::core::ErrorCode code) noexcept {
  using yacut::core::ErrorCode;
  switch (code) {
    case ErrorCode::none:
      return YACutErrorCodeOK;
    case ErrorCode::invalid_argument:
      return YACutErrorCodeInvalidArgument;
    case ErrorCode::not_registered:
      return YACutErrorCodeNotFound;
    case ErrorCode::not_ready:
    case ErrorCode::shutting_down:
    case ErrorCode::no_slot:
      return YACutErrorCodeNotReady;
    case ErrorCode::cancelled:
      return YACutErrorCodeCancelled;
    case ErrorCode::container_open_failed:
    case ErrorCode::container_seek_failed:
    case ErrorCode::container_read_failed:
    case ErrorCode::container_write_failed:
      return YACutErrorCodeContainerOpenFailed;
    case ErrorCode::decode_failed:
    case ErrorCode::missing_parameter_sets:
      return YACutErrorCodeDecodeFailed;
    case ErrorCode::session_invalidated:
      return YACutErrorCodeSessionInvalidated;
    case ErrorCode::unsupported_format:
    case ErrorCode::audio_encode_config_unsupported:
      return YACutErrorCodeUnsupported;
    case ErrorCode::render_failed:
      return YACutErrorCodeRenderFailed;
    case ErrorCode::surface_lost:
      return YACutErrorCodeSurfaceLost;
    case ErrorCode::device_lost:
      return YACutErrorCodeDeviceLost;
    case ErrorCode::encode_failed:
    case ErrorCode::audio_encode_failed:
      return YACutErrorCodeEncodeFailed;
    case ErrorCode::mux_pts_not_monotonic:
      return YACutErrorCodeMuxFailed;
    case ErrorCode::audio_failed:
      return YACutErrorCodeAudioFailed;
    default:
      return YACutErrorCodeInternal;
  }
}

inline NSError* make_error(yacut::core::ErrorCode code, NSString* _Nullable detail = nil) {
  const std::string_view msg = yacut::core::error_message(code);
  NSString* desc = detail != nil ? detail : to_nsstring(msg);
  return [NSError errorWithDomain:YACutErrorDomain
                             code:to_objc_error_code(code)
                         userInfo:@{
                           NSLocalizedDescriptionKey : desc,
                           @"YACutRawErrorCode" : @(static_cast<int>(code)),
                         }];
}

inline BOOL fill_error(yacut::core::Status status, NSError* _Nullable* _Nullable out_error,
                       NSString* _Nullable detail = nil) {
  if (status.ok()) {
    return YES;
  }
  if (out_error != nullptr) {
    *out_error = make_error(status.error(), detail);
  }
  return NO;
}

inline UIImage* _Nullable make_uiimage_from_bgra(const yacut::editor::GrabbedFrame& frame) {
  if (frame.width == 0U || frame.height == 0U || frame.stride == 0U || frame.pixels.empty()) {
    return nil;
  }
  NSData* pixel_data = [NSData dataWithBytes:frame.pixels.data() length:frame.pixels.size()];
  CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixel_data);
  if (provider == nullptr) {
    return nil;
  }
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  const CGBitmapInfo bitmap_info =
      static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
      static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
  CGImageRef cg_img = CGImageCreate(frame.width, frame.height, 8, 32, frame.stride, cs,
                                    bitmap_info, provider, nullptr, false,
                                    kCGRenderingIntentDefault);
  CGColorSpaceRelease(cs);
  CGDataProviderRelease(provider);
  if (cg_img == nullptr) {
    return nil;
  }
  UIImage* image = [UIImage imageWithCGImage:cg_img];
  CGImageRelease(cg_img);
  return image;
}

}  // namespace yacut::ios_sdk

@interface YACutRuntimeEvent (Internal)
- (instancetype)initWithCppEvent:(const yacut::editor::RuntimeEvent&)event;
@end

@interface YACutExportCheckpoint (Internal)
- (instancetype)initWithCppCheckpoint:(yacut::editor::ExportCheckpoint)checkpoint;
- (const yacut::editor::ExportCheckpoint&)cppCheckpoint;
@end

@interface YACutStageMetric (Internal)
- (instancetype)initWithName:(NSString*)name
                       count:(NSUInteger)count
                       p50Ms:(double)p50Ms
                       p95Ms:(double)p95Ms
                presentP50Ms:(double)presentP50Ms
                  hasPresent:(BOOL)hasPresent;
@end

@interface YACutTransportSnapshot (Internal)
- (instancetype)initWithCppSnapshot:(const yacut::core::TransportSnapshot&)snap;
@end

@interface YACutExportSnapshot (Internal)
- (instancetype)initWithCppSnapshot:(const yacut::editor::ExportSnapshot&)snap;
@end

@interface YACutGrabbedFrame (Internal)
- (instancetype)initWithImage:(UIImage*)image
                        width:(uint32_t)width
                       height:(uint32_t)height
                   expectedMs:(double)expectedMs
                     actualMs:(double)actualMs;
@end

@interface YACutPlayer (Internal)
- (instancetype)initWithEditorState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state;
@end

@interface YACutExporter (Internal)
- (instancetype)initWithEditorState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state;
@end

@interface YACutGrabber (Internal)
- (instancetype)initWithEditorState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state;
@end

@interface YACutEditor (Internal)
- (instancetype)initWithState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state;
@end

NS_ASSUME_NONNULL_END
