// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// CLI 命令退出码（与 C++ `yacut::cli::ExitCode` 及桌面 `yacut` 二进制保持 1:1 一致）。
typedef NS_ENUM(NSInteger, YACutCLIExitCode) {
  YACutCLIExitCodeOK = 0,
  YACutCLIExitCodeRuntimeError = 1,
  YACutCLIExitCodeUsageError = 2,
  YACutCLIExitCodeValidationError = 3,
  YACutCLIExitCodeCancelled = 4,
};

/// CLI 会话级默认配置（适合在 Agent App 中按“对话 / 任务”创建并持有）。
@interface YACutCLISessionConfig : NSObject
/// 相对路径解析基准目录（不会修改进程全局 cwd）。
@property(nonatomic, copy, nullable) NSString* workingDirectory;
/// 可选：路径沙箱根目录；非空时拒绝任何越界路径访问。
@property(nonatomic, copy, nullable) NSString* sandboxRoot;
/// 可选：默认启用 JSON 输出模式（等价于自动附加 `--json`），默认 NO。
@property(nonatomic, assign) BOOL defaultJSON;
@end

/// 单次 CLI 命令执行结果。
@interface YACutCLIResult : NSObject
@property(nonatomic, assign, readonly) YACutCLIExitCode exitCode;
@property(nonatomic, copy, readonly) NSString* stdoutText;
@property(nonatomic, copy, readonly) NSString* stderrText;
@end

/// 单次异步 CLI 命令任务句柄（线程安全，可独立取消）。
@interface YACutCLITask : NSObject
- (instancetype)init NS_UNAVAILABLE;
/// 取消当前命令（幂等、线程安全、不阻塞）。
- (void)cancel;
@property(nonatomic, assign, readonly) BOOL cancelled;
@end

typedef void (^YACutCLIStreamHandler)(NSString* chunk);
typedef void (^YACutCLICompletionHandler)(YACutCLIResult* result);

/// 轻量 CLI 会话实例（对应 C++ `yacut::cli::CliSession`）：
/// - 线程安全：支持多线程并发提交命令行字符串、取消与关闭；
/// - 析构安全：`dealloc` / `close` 仅标闭并在锁外广播取消，绝不阻塞主线程或触发 UAF。
@interface YACutCLISession : NSObject

- (instancetype)initWithConfig:(nullable YACutCLISessionConfig*)config NS_DESIGNATED_INITIALIZER;
+ (instancetype)sessionWithConfig:(nullable YACutCLISessionConfig*)config;

/// 异步在后台队列执行内存命令行字符串（容错可选前导 `"yacut"`）。
- (YACutCLITask*)runCommand:(NSString*)commandLine
                   onStdout:(nullable YACutCLIStreamHandler)onStdout
                   onStderr:(nullable YACutCLIStreamHandler)onStderr
                 completion:(YACutCLICompletionHandler)completion;

/// 取消该会话下当前全部在途命令（会话本身仍可继续使用）。
- (void)cancelAll;

/// 关闭会话：拒绝后续新命令并广播取消全部在途命令（幂等、非阻塞）。
- (void)close;

@property(nonatomic, assign, readonly) BOOL closed;
@property(nonatomic, assign, readonly) NSUInteger activeCommandCount;

/// 返回内置的 Markdown 命令参考文档，可直接注入 Agent 的 Tool Description / System Prompt。
+ (NSString*)commandReferenceMarkdown;

@end

NS_ASSUME_NONNULL_END
