// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <YACut/YACutExporter.h>
#import <YACut/YACutGrabber.h>
#import <YACut/YACutPlayer.h>
#import <YACut/YACutTypes.h>

NS_ASSUME_NONNULL_BEGIN

/// 编辑器初始化配置（对应 C++ `EditorConfig`）。
@interface YACutEditorConfig : NSObject
/// 草稿中相对素材路径的解析根目录。
@property(nonatomic, copy) NSString* resourceRoot;
/// 编辑器基准帧率（默认 30/1）。
@property(nonatomic, assign) uint32_t fpsNum;
@property(nonatomic, assign) uint32_t fpsDen;
/// 是否优先使用 Metal GPU 离屏渲染，默认 YES。
@property(nonatomic, assign) BOOL preferGPU;
@property(nonatomic, assign) YACutWorkingPrecision workingPrecision;
@property(nonatomic, assign) YACutWorkingColorSpace workingColorSpace;
/// 是否开启 1s 窗口分阶段性能采集，默认 NO。
@property(nonatomic, assign) BOOL enableMetrics;
@end

/// 图层几何包围盒（对应 C++ `ClipBounds`）。
@interface YACutClipBounds : NSObject
@property(nonatomic, copy, readonly) NSString* trackId;
@property(nonatomic, copy, readonly) NSString* clipId;
@property(nonatomic, assign, readonly) uint32_t layer;
@property(nonatomic, assign, readonly) CGRect normalizedRect;
@end

/// 编辑器总控对象（对应 C++ `YACutEditor`）：
/// 负责草稿加载/热更新、资源包注册、轻量克隆，以及 Player / Exporter / Grabber 三个控制面的挂载与原位切换。
@interface YACutEditor : NSObject

- (instancetype)init NS_UNAVAILABLE;

+ (nullable instancetype)editorWithConfig:(YACutEditorConfig*)config
                                    error:(NSError* _Nullable* _Nullable)error;

// ---- 草稿与参数热更新 ----
- (BOOL)loadDraftJSON:(NSString*)json error:(NSError* _Nullable* _Nullable)error;
- (BOOL)updateParamsPatchJSON:(NSString*)patchJSON error:(NSError* _Nullable* _Nullable)error;

- (BOOL)registerEffectPackage:(NSString*)packageId
                    localPath:(NSString*)localPath
                        error:(NSError* _Nullable* _Nullable)error;
- (void)unregisterEffectPackage:(NSString*)packageId;

// ---- 只读元数据 ----
@property(nonatomic, assign, readonly) BOOL loaded;
@property(nonatomic, assign, readonly) uint32_t canvasWidth;
@property(nonatomic, assign, readonly) uint32_t canvasHeight;
@property(nonatomic, assign, readonly) double durationMs;
@property(nonatomic, assign, readonly) uint32_t fpsNum;
@property(nonatomic, assign, readonly) uint32_t fpsDen;
@property(nonatomic, copy, readonly) NSArray<NSString*>* warnings;
@property(nonatomic, assign, readonly) YACutEditorTarget currentTarget;
@property(nonatomic, assign, readonly) BOOL usingGPURenderer;

// ---- 几何拾取与调试转储 ----
- (nullable YACutClipBounds*)hitTestAtMs:(double)ms normX:(double)normX normY:(double)normY;
- (NSArray<YACutClipBounds*>*)queryLayerBoundsAtMs:(double)ms;
- (NSString*)dumpPlan;
- (NSString*)dumpPlanAtMs:(double)ms;

// ---- 轻量克隆（边播边后台导出 / 并发抽帧） ----
- (nullable YACutEditor*)cloneEditorWithError:(NSError* _Nullable* _Nullable)error;

// ---- 三大控制面门面（与 Editor 同寿） ----
@property(nonatomic, strong, readonly) YACutPlayer* player;
@property(nonatomic, strong, readonly) YACutExporter* exporter;
@property(nonatomic, strong, readonly) YACutGrabber* grabber;

// ---- 目标挂载 / 原位切换 / 释放 ----
- (BOOL)attachPlayerWithMetalLayer:(CAMetalLayer*)layer
                     drawableWidth:(uint32_t)widthPx
                    drawableHeight:(uint32_t)heightPx
                            config:(nullable YACutPlayerConfig*)config
                             error:(NSError* _Nullable* _Nullable)error;
- (BOOL)retargetToPlayerWithMetalLayer:(CAMetalLayer*)layer
                         drawableWidth:(uint32_t)widthPx
                        drawableHeight:(uint32_t)heightPx
                                config:(nullable YACutPlayerConfig*)config
                                 error:(NSError* _Nullable* _Nullable)error;

- (BOOL)attachExporterWithConfig:(YACutExportConfig*)config
                           error:(NSError* _Nullable* _Nullable)error;
- (BOOL)retargetToExporterWithConfig:(YACutExportConfig*)config
                               error:(NSError* _Nullable* _Nullable)error;

- (BOOL)attachGrabberWithConfig:(nullable YACutGrabberConfig*)config
                          error:(NSError* _Nullable* _Nullable)error;
- (BOOL)retargetToGrabberWithConfig:(nullable YACutGrabberConfig*)config
                              error:(NSError* _Nullable* _Nullable)error;

- (BOOL)detachTargetWithError:(NSError* _Nullable* _Nullable)error;
- (BOOL)releaseResourcesWithError:(NSError* _Nullable* _Nullable)error;

// ---- 生命周期挂起、恢复、Surface 热替换与内存裁剪 ----
/// 轻/深挂起：自动记录当前形态、playhead 书签与播放意图；幂等可重入。
- (BOOL)suspendWithLevel:(YACutSuspendLevel)level
                   error:(NSError* _Nullable* _Nullable)error;

/// 恢复预览：绑定原/新 CAMetalLayer，自动重建缺失渲染器与管线并刷新书签首帧。
/// `resumePlayback` 为 NO 时仅刷新画面不自动出声，适合 iOS 回前台默认策略。
- (BOOL)resumePlayerWithMetalLayer:(CAMetalLayer*)layer
                     drawableWidth:(uint32_t)widthPx
                    drawableHeight:(uint32_t)heightPx
                            config:(nullable YACutPlayerConfig*)config
                    resumePlayback:(BOOL)resumePlayback
                             error:(NSError* _Nullable* _Nullable)error;

/// 热替换 Surface；传 nil 表示安全摘除已失效的 Surface（进入轻挂起无 Surface 态）。
- (BOOL)replaceSurfaceWithMetalLayer:(nullable CAMetalLayer*)layer
                       drawableWidth:(uint32_t)widthPx
                      drawableHeight:(uint32_t)heightPx
                               error:(NSError* _Nullable* _Nullable)error;

/// 释放瞬态 GPU/纹理池与静态特效缓存（不中断当前附着态）。
- (void)trimMemory;

/// 注册或清除运行时生命周期/故障事件回调（在主队列异步派发）。
- (void)setRuntimeEventHandler:(nullable YACutRuntimeEventHandler)handler;

// ---- 预览画布辅助（仅在挂载 Player 时生效） ----
- (void)updateDrawableWidth:(uint32_t)widthPx height:(uint32_t)heightPx;
- (void)setSurfaceFillMode:(YACutFillMode)fillMode;
- (void)setBackgrounded:(BOOL)backgrounded;

@property(nonatomic, assign, readonly) uint64_t presentedFrames;
@property(nonatomic, assign, readonly) BOOL usingMetalSurface;
@property(nonatomic, assign, readonly) BOOL hdrEdrActive;
@property(nonatomic, assign, readonly) float edrHeadroom;
@property(nonatomic, copy, readonly) NSArray<YACutStageMetric*>* metricsSnapshot;

@end

NS_ASSUME_NONNULL_END
