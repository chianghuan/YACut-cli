// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <YACut/YACutTypes.h>

NS_ASSUME_NONNULL_BEGIN

@interface YACutGrabberConfig : NSObject
@property(nonatomic, copy, nullable) NSString* preferredImageEncoder;
@end

@interface YACutGrabOptions : NSObject
@property(nonatomic, assign) uint32_t width;
@property(nonatomic, assign) uint32_t height;
@property(nonatomic, assign) YACutFillMode fillMode;
@property(nonatomic, assign) BOOL alignEven;
@property(nonatomic, assign) BOOL keyframeOnly;
@end

@interface YACutGrabSaveOptions : NSObject
@property(nonatomic, strong) YACutGrabOptions* grab;
@property(nonatomic, assign) YACutImageEncodeFormat format;
@property(nonatomic, assign) int32_t jpegQuality;
@property(nonatomic, assign) int32_t webpQuality;
@end

@interface YACutGrabbedFrame : NSObject
@property(nonatomic, strong, readonly) UIImage* image;
@property(nonatomic, assign, readonly) uint32_t width;
@property(nonatomic, assign, readonly) uint32_t height;
@property(nonatomic, assign, readonly) double expectedMs;
@property(nonatomic, assign, readonly) double actualMs;
@end

typedef void (^YACutGrabBatchItemHandler)(NSUInteger requestIndex,
                                          double requestedMs,
                                          YACutGrabbedFrame* _Nullable frame,
                                          NSError* _Nullable error);
typedef void (^YACutGrabBatchFinishHandler)(NSUInteger requestedCount,
                                            NSUInteger completedCount,
                                            NSError* _Nullable error);

/// 控制面 3：时间线抽帧截图控制器（生命周期与所属 `YACutEditor` 绑定）。
@interface YACutGrabber : NSObject

- (instancetype)init NS_UNAVAILABLE;

@property(nonatomic, assign, readonly) BOOL active;
@property(nonatomic, assign, readonly) BOOL batchRunning;

/// 同步抓取时间线指定时刻的合成画面并返回 UIImage。
- (nullable YACutGrabbedFrame*)grabFrameAtMs:(double)ms
                                     options:(nullable YACutGrabOptions*)options
                                       error:(NSError* _Nullable* _Nullable)error;

/// 同步抓取并原子保存为 PNG / JPEG / BMP / WebP 文件。
- (BOOL)saveFrameAtMs:(double)ms
               toPath:(NSString*)outputPath
              options:(nullable YACutGrabSaveOptions*)options
                error:(NSError* _Nullable* _Nullable)error;

/// 生成 N×M 带时间码网格拼图（Contact Sheet）。
- (BOOL)saveContactSheetToPath:(NSString*)outputPath
                       columns:(uint32_t)columns
                          rows:(uint32_t)rows
                     cellWidth:(uint32_t)cellWidth
                  drawTimecode:(BOOL)drawTimecode
                         error:(NSError* _Nullable* _Nullable)error;

/// 异步批量抓帧（回调在主队列触发）。
- (BOOL)grabBatchAsyncAtTimestampsMs:(NSArray<NSNumber*>*)timestampsMs
                             options:(nullable YACutGrabOptions*)options
                              onItem:(YACutGrabBatchItemHandler)onItem
                            onFinish:(YACutGrabBatchFinishHandler)onFinish
                               error:(NSError* _Nullable* _Nullable)error;

- (BOOL)cancelBatchWithError:(NSError* _Nullable* _Nullable)error;
- (BOOL)waitBatchWithError:(NSError* _Nullable* _Nullable)error;

@end

NS_ASSUME_NONNULL_END
