// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutInternal.h"

@implementation YACutGrabberConfig
@end

@implementation YACutGrabOptions
- (instancetype)init {
  self = [super init];
  if (self != nil) {
    _fillMode = YACutFillModeAspectFit;
  }
  return self;
}
@end

@implementation YACutGrabSaveOptions
- (instancetype)init {
  self = [super init];
  if (self != nil) {
    _grab = [[YACutGrabOptions alloc] init];
    _format = YACutImageEncodeFormatPNG;
    _jpegQuality = 90;
    _webpQuality = 85;
  }
  return self;
}
@end

@implementation YACutGrabbedFrame
- (instancetype)initWithImage:(UIImage*)image
                        width:(uint32_t)width
                       height:(uint32_t)height
                   expectedMs:(double)expectedMs
                     actualMs:(double)actualMs {
  self = [super init];
  if (self != nil) {
    _image = image;
    _width = width;
    _height = height;
    _expectedMs = expectedMs;
    _actualMs = actualMs;
  }
  return self;
}
@end

namespace {

yacut::editor::GrabOptions to_cpp_grab_options(YACutGrabOptions* _Nullable opts) {
  yacut::editor::GrabOptions out{};
  if (opts != nil) {
    out.width = opts.width;
    out.height = opts.height;
    out.fill_mode = yacut::ios_sdk::to_cpp_fill_mode(opts.fillMode);
    out.align_even = (opts.alignEven == YES);
    out.keyframe_only = (opts.keyframeOnly == YES);
  }
  return out;
}

yacut::hal::ImageEncodeFormat to_cpp_image_format(YACutImageEncodeFormat fmt) noexcept {
  switch (fmt) {
    case YACutImageEncodeFormatPNG:
      return yacut::hal::ImageEncodeFormat::png;
    case YACutImageEncodeFormatJPEG:
      return yacut::hal::ImageEncodeFormat::jpeg;
    case YACutImageEncodeFormatBMP:
      return yacut::hal::ImageEncodeFormat::bmp;
    case YACutImageEncodeFormatWebP:
      return yacut::hal::ImageEncodeFormat::webp;
  }
  return yacut::hal::ImageEncodeFormat::png;
}

}  // namespace

@implementation YACutGrabber {
  std::shared_ptr<yacut::ios_sdk::EditorState> _state;
}

- (instancetype)initWithEditorState:(std::shared_ptr<yacut::ios_sdk::EditorState>)state {
  self = [super init];
  if (self != nil) {
    _state = std::move(state);
  }
  return self;
}

- (BOOL)active {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->grabber().active()) ? YES : NO;
}

- (BOOL)batchRunning {
  std::lock_guard<std::mutex> lock(_state->mutex);
  return (_state->editor != nullptr && _state->editor->grabber().batch_running()) ? YES : NO;
}

- (nullable YACutGrabbedFrame*)grabFrameAtMs:(double)ms
                                     options:(nullable YACutGrabOptions*)options
                                       error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
    return nil;
  }
  auto res = _state->editor->grabber().grab(yacut::ios_sdk::ms_to_ns(std::max(0.0, ms)),
                                            to_cpp_grab_options(options));
  if (!res) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(res.error());
    }
    return nil;
  }
  const auto& frame = res.value();
  UIImage* image = yacut::ios_sdk::make_uiimage_from_bgra(frame);
  if (image == nil) {
    if (error != nullptr) {
      *error = yacut::ios_sdk::make_error(yacut::core::ErrorCode::render_failed,
                                          @"无法将抓取帧转换为 UIImage");
    }
    return nil;
  }
  return [[YACutGrabbedFrame alloc] initWithImage:image
                                            width:frame.width
                                           height:frame.height
                                       expectedMs:yacut::ios_sdk::ns_to_ms(frame.expect_pts)
                                         actualMs:yacut::ios_sdk::ns_to_ms(frame.actual_pts)];
}

- (BOOL)saveFrameAtMs:(double)ms
               toPath:(NSString*)outputPath
              options:(nullable YACutGrabSaveOptions*)options
                error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::GrabSaveOptions save_opts{};
  if (options != nil) {
    save_opts.grab = to_cpp_grab_options(options.grab);
    save_opts.format = to_cpp_image_format(options.format);
    save_opts.jpeg_quality = options.jpegQuality;
    save_opts.webp_quality = options.webpQuality;
  }
  return yacut::ios_sdk::fill_error(
      _state->editor->grabber().save(yacut::ios_sdk::ms_to_ns(std::max(0.0, ms)),
                                     std::string(outputPath.UTF8String), save_opts),
      error);
}

- (BOOL)saveContactSheetToPath:(NSString*)outputPath
                       columns:(uint32_t)columns
                          rows:(uint32_t)rows
                     cellWidth:(uint32_t)cellWidth
                  drawTimecode:(BOOL)drawTimecode
                         error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  yacut::editor::ContactSheetOptions opts{};
  opts.columns = std::max<uint32_t>(1U, columns);
  opts.rows = std::max<uint32_t>(1U, rows);
  opts.cell_width = std::max<uint32_t>(64U, cellWidth);
  opts.draw_timecode = (drawTimecode == YES);
  return yacut::ios_sdk::fill_error(
      _state->editor->grabber().save_contact_sheet(std::string(outputPath.UTF8String), opts),
      error);
}

- (BOOL)grabBatchAsyncAtTimestampsMs:(NSArray<NSNumber*>*)timestampsMs
                             options:(nullable YACutGrabOptions*)options
                              onItem:(YACutGrabBatchItemHandler)onItem
                            onFinish:(YACutGrabBatchFinishHandler)onFinish
                               error:(NSError* _Nullable* _Nullable)error {
  std::lock_guard<std::mutex> lock(_state->mutex);
  if (_state->editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  std::vector<std::chrono::nanoseconds> ts;
  ts.reserve(timestampsMs.count);
  for (NSNumber* n in timestampsMs) {
    ts.push_back(yacut::ios_sdk::ms_to_ns(std::max(0.0, n.doubleValue)));
  }

  YACutGrabBatchItemHandler item_cb = [onItem copy];
  YACutGrabBatchFinishHandler finish_cb = [onFinish copy];

  const auto st = _state->editor->grabber().grab_batch_async(
      ts,
      [item_cb](yacut::editor::GrabBatchItem item) {
        const NSUInteger idx = static_cast<NSUInteger>(item.request_index);
        const double req_ms = yacut::ios_sdk::ns_to_ms(item.requested_pts);
        YACutGrabbedFrame* frame_obj = nil;
        NSError* err_obj = nil;
        if (item.frame) {
          const auto& f = item.frame.value();
          if (UIImage* img = yacut::ios_sdk::make_uiimage_from_bgra(f); img != nil) {
            frame_obj = [[YACutGrabbedFrame alloc] initWithImage:img
                                                           width:f.width
                                                          height:f.height
                                                      expectedMs:yacut::ios_sdk::ns_to_ms(f.expect_pts)
                                                        actualMs:yacut::ios_sdk::ns_to_ms(f.actual_pts)];
          } else {
            err_obj = yacut::ios_sdk::make_error(yacut::core::ErrorCode::render_failed);
          }
        } else {
          err_obj = yacut::ios_sdk::make_error(item.frame.error());
        }
        dispatch_async(dispatch_get_main_queue(), ^{
          if (item_cb != nil) {
            item_cb(idx, req_ms, frame_obj, err_obj);
          }
        });
      },
      [finish_cb](const yacut::editor::GrabBatchSummary& summary) {
        const NSUInteger req_cnt = static_cast<NSUInteger>(summary.requested_count);
        const NSUInteger done_cnt = static_cast<NSUInteger>(summary.completed_count);
        NSError* err_obj =
            summary.status.ok() ? nil : yacut::ios_sdk::make_error(summary.status.error());
        dispatch_async(dispatch_get_main_queue(), ^{
          if (finish_cb != nil) {
            finish_cb(req_cnt, done_cnt, err_obj);
          }
        });
      },
      to_cpp_grab_options(options));
  return yacut::ios_sdk::fill_error(st, error);
}

- (BOOL)cancelBatchWithError:(NSError* _Nullable* _Nullable)error {
  yacut::editor::YACutEditor* raw_editor = nullptr;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    raw_editor = _state->editor.get();
  }
  if (raw_editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(raw_editor->grabber().cancel_batch(), error);
}

- (BOOL)waitBatchWithError:(NSError* _Nullable* _Nullable)error {
  yacut::editor::YACutEditor* raw_editor = nullptr;
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    raw_editor = _state->editor.get();
  }
  if (raw_editor == nullptr) {
    return yacut::ios_sdk::fill_error(yacut::core::ErrorCode::not_ready, error);
  }
  return yacut::ios_sdk::fill_error(raw_editor->grabber().wait_batch(), error);
}

@end
