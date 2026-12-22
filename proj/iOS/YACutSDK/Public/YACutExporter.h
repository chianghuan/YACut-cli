// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>
#import <YACut/YACutTypes.h>

NS_ASSUME_NONNULL_BEGIN

/// 导出预设元信息（对应 C++ `ExportPresetInfo`）。
@interface YACutExportPresetInfo : NSObject
@property(nonatomic, copy, readonly) NSString* name;
@property(nonatomic, copy, readonly) NSString* group;
@property(nonatomic, copy, readonly) NSString* presetDescription;
@property(nonatomic, assign, readonly) BOOL hasTargetLUFS;
@property(nonatomic, assign, readonly) float targetLUFS;
@end

/// 离线导出配置（对应 C++ `ExportConfig`）。
@interface YACutExportConfig : NSObject
@property(nonatomic, copy) NSString* outputPath;
/// 可选交付预设名（如 `"web_compat_h264"` / `"youtube_1080p_sdr"` / `"mobile_hdr_hlg"`）。
@property(nonatomic, copy, nullable) NSString* presetName;
/// 容器格式（如 `"mp4"` / `"mov"` / `"m4a"`）；为空时按 preset 默认。
@property(nonatomic, copy, nullable) NSString* containerFormat;
/// 目标宽高；0 表示沿用 preset 或草稿画布尺寸。
@property(nonatomic, assign) uint32_t width;
@property(nonatomic, assign) uint32_t height;
/// 可选导出帧率覆写；fpsNum == 0 时沿用 Editor 帧率。
@property(nonatomic, assign) uint32_t fpsNum;
@property(nonatomic, assign) uint32_t fpsDen;
@property(nonatomic, assign) BOOL fastStart;
/// 可选导出区间（毫秒）；exportOutMs <= 0 表示导出至片尾。
@property(nonatomic, assign) double exportInMs;
@property(nonatomic, assign) double exportOutMs;

+ (instancetype)configWithOutputPath:(NSString*)outputPath;
+ (instancetype)configWithPresetName:(NSString*)presetName outputPath:(NSString*)outputPath;
+ (NSArray<YACutExportPresetInfo*>*)availablePresets;
@end

/// 导出只读进度快照（对应 C++ `ExportSnapshot`）。
@interface YACutExportSnapshot : NSObject
@property(nonatomic, assign, readonly) YACutExportState state;
@property(nonatomic, assign, readonly) uint64_t committedFrames;
@property(nonatomic, assign, readonly) uint64_t totalFrames;
@property(nonatomic, assign, readonly) uint64_t bytesWritten;
@property(nonatomic, assign, readonly) double exportedMs;
@property(nonatomic, assign, readonly) double exportDurationMs;
@property(nonatomic, assign, readonly) double draftDurationMs;
@property(nonatomic, assign, readonly) double progress;
@property(nonatomic, copy, readonly) NSString* activeVideoBackend;
@property(nonatomic, copy, readonly) NSString* activeAudioBackend;
@property(nonatomic, strong, readonly, nullable) NSError* error;
@end

typedef void (^YACutExportProgressHandler)(YACutExportSnapshot* snapshot);

/// 后台导出暂停与断点续导的可持久化断点（对应 C++ `ExportCheckpoint`）。
@interface YACutExportCheckpoint : NSObject

- (instancetype)init NS_UNAVAILABLE;

@property(nonatomic, assign, readonly) uint32_t schemaVersion;
@property(nonatomic, copy, readonly) NSString* outputPath;
@property(nonatomic, copy, readonly) NSString* stagingDir;
@property(nonatomic, copy, readonly) NSString* draftFingerprint;
@property(nonatomic, assign, readonly) uint64_t nextVideoFrameIndex;
@property(nonatomic, assign, readonly) uint64_t totalVideoFrames;
@property(nonatomic, assign, readonly) int64_t nextAudioSample;
@property(nonatomic, assign, readonly) uint64_t audioPcmFrames;
@property(nonatomic, assign, readonly) BOOL hasMeasuredLUFS;
@property(nonatomic, assign, readonly) double measuredLUFS;
@property(nonatomic, copy, readonly) NSArray<NSString*>* segmentPaths;
@property(nonatomic, assign, readonly) double exportInMs;
@property(nonatomic, assign, readonly) double exportOutMs;
@property(nonatomic, assign, readonly) BOOL valid;

/// 序列化为 JSON 字符串，供宿主持久化到磁盘以支持跨挂起/杀进程续导。
- (NSString*)toJSON;

/// 从 JSON 字符串反序列化断点；格式非法或 schema 不兼容时返回 nil 并填充 error。
+ (nullable instancetype)checkpointFromJSON:(NSString*)json
                                      error:(NSError* _Nullable* _Nullable)error;

@end

/// 控制面 2：离线导出控制器（生命周期与所属 `YACutEditor` 绑定）。
@interface YACutExporter : NSObject

- (instancetype)init NS_UNAVAILABLE;

/// 注册或清除导出进度回调（在主队列异步派发）。
- (void)setProgressHandler:(nullable YACutExportProgressHandler)handler;

/// 异步启动导出；若传入非空 progressHandler 则同时更新进度回调。
- (BOOL)startWithProgressHandler:(nullable YACutExportProgressHandler)progressHandler
                           error:(NSError* _Nullable* _Nullable)error;

/// 请求取消当前导出任务。
- (BOOL)cancelWithError:(NSError* _Nullable* _Nullable)error;

/// 在当前帧边界安全排空编码器、封口已完成分段并释放编解码/GPU 资源，返回可持久化断点。
/// 请勿在进度回调内同步调用。
- (nullable YACutExportCheckpoint*)pauseAndCheckpointWithError:(NSError* _Nullable* _Nullable)error;

/// 从断点异步恢复导出（可跨 suspend(deep) 或跨进程重启）。
- (BOOL)startFromCheckpoint:(YACutExportCheckpoint*)checkpoint
            progressHandler:(nullable YACutExportProgressHandler)progressHandler
                      error:(NSError* _Nullable* _Nullable)error;

/// 主动放弃未完成断点并安全清理磁盘暂存目录及临时分段（不触碰 outputPath）。
+ (void)discardCheckpoint:(YACutExportCheckpoint*)checkpoint;

/// 阻塞等待导出结束（请在后台队列调用，禁止在主线程或进度回调内调用）。
- (BOOL)waitWithError:(NSError* _Nullable* _Nullable)error;

@property(nonatomic, strong, readonly) YACutExportSnapshot* snapshot;
@property(nonatomic, assign, readonly) BOOL active;
@property(nonatomic, assign, readonly) BOOL running;

@end

NS_ASSUME_NONNULL_END
