// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#import "YACutCLI.h"

#include <memory>
#include <string>
#include <string_view>

#include "yacut/cli/cli.hpp"

namespace {

NSString* nsstring_from_utf8(std::string_view sv) {
  if (sv.empty()) {
    return @"";
  }
  NSString* str = [[NSString alloc] initWithBytes:sv.data()
                                           length:sv.size()
                                         encoding:NSUTF8StringEncoding];
  return str != nil ? str : @"";
}

std::string utf8_from_nsstring(NSString* _Nullable str) {
  if (str == nil) {
    return {};
  }
  const char* utf8 = str.UTF8String;
  return utf8 != nullptr ? std::string(utf8) : std::string{};
}

YACutCLIExitCode to_objc_exit_code(yacut::cli::ExitCode code) noexcept {
  switch (code) {
    case yacut::cli::ExitCode::ok:
      return YACutCLIExitCodeOK;
    case yacut::cli::ExitCode::runtime_error:
      return YACutCLIExitCodeRuntimeError;
    case yacut::cli::ExitCode::usage_error:
      return YACutCLIExitCodeUsageError;
    case yacut::cli::ExitCode::validation_error:
      return YACutCLIExitCodeValidationError;
    case yacut::cli::ExitCode::cancelled:
      return YACutCLIExitCodeCancelled;
  }
  return YACutCLIExitCodeRuntimeError;
}

}  // namespace

@implementation YACutCLISessionConfig
@end

@interface YACutCLIResult ()
- (instancetype)initWithCppResult:(const yacut::cli::CliResult&)cppResult;
@end

@implementation YACutCLIResult

- (instancetype)initWithCppResult:(const yacut::cli::CliResult&)cppResult {
  self = [super init];
  if (self != nil) {
    _exitCode = to_objc_exit_code(cppResult.exit_code);
    _stdoutText = [nsstring_from_utf8(cppResult.stdout_text) copy];
    _stderrText = [nsstring_from_utf8(cppResult.stderr_text) copy];
  }
  return self;
}

@end

@interface YACutCLITask () {
  std::shared_ptr<yacut::cli::CliCancelSource> _cancelSource;
}
- (instancetype)initWithCancelSource:(std::shared_ptr<yacut::cli::CliCancelSource>)cancelSource;
@end

@implementation YACutCLITask

- (instancetype)initWithCancelSource:(std::shared_ptr<yacut::cli::CliCancelSource>)cancelSource {
  self = [super init];
  if (self != nil) {
    _cancelSource = std::move(cancelSource);
  }
  return self;
}

- (void)cancel {
  if (_cancelSource) {
    _cancelSource->cancel();
  }
}

- (BOOL)cancelled {
  return (_cancelSource && _cancelSource->is_cancelled()) ? YES : NO;
}

@end

@implementation YACutCLISession {
  std::shared_ptr<yacut::cli::CliSession> _session;
  dispatch_queue_t _workQueue;
}

- (instancetype)init {
  return [self initWithConfig:nil];
}

- (instancetype)initWithConfig:(nullable YACutCLISessionConfig*)config {
  self = [super init];
  if (self != nil) {
    yacut::cli::CliSessionConfig cfg{};
    if (config != nil) {
      cfg.working_dir = utf8_from_nsstring(config.workingDirectory);
      cfg.sandbox_root = utf8_from_nsstring(config.sandboxRoot);
      cfg.default_json = (config.defaultJSON == YES);
    }
    _session = std::make_shared<yacut::cli::CliSession>(std::move(cfg));
    _workQueue = dispatch_queue_create("com.yacut.sdk.cli.session", DISPATCH_QUEUE_CONCURRENT);
  }
  return self;
}

+ (instancetype)sessionWithConfig:(nullable YACutCLISessionConfig*)config {
  return [[self alloc] initWithConfig:config];
}

- (void)dealloc {
  // Non-blocking close: marks closed and broadcasts cancel outside locks;
  // in-flight GCD blocks retain their own shared_ptr<CliSession> safely.
  if (_session) {
    _session->close();
  }
}

- (YACutCLITask*)runCommand:(NSString*)commandLine
                   onStdout:(nullable YACutCLIStreamHandler)onStdout
                   onStderr:(nullable YACutCLIStreamHandler)onStderr
                 completion:(YACutCLICompletionHandler)completion {
  auto cancelSource = std::make_shared<yacut::cli::CliCancelSource>();
  YACutCLITask* task = [[YACutCLITask alloc] initWithCancelSource:cancelSource];
  std::shared_ptr<yacut::cli::CliSession> session = _session;
  std::string cmdUtf8 = utf8_from_nsstring(commandLine);
  YACutCLIStreamHandler stdoutBlock = [onStdout copy];
  YACutCLIStreamHandler stderrBlock = [onStderr copy];
  YACutCLICompletionHandler completionBlock = [completion copy];

  dispatch_async(_workQueue, ^{
    @autoreleasepool {
      yacut::cli::CliRunOptions opts{};
      opts.cancel_source = cancelSource;
      opts.capture_output = true;
      if (stdoutBlock != nil) {
        opts.on_stdout = [stdoutBlock](std::string_view chunk) {
          @autoreleasepool {
            stdoutBlock(nsstring_from_utf8(chunk));
          }
        };
      }
      if (stderrBlock != nil) {
        opts.on_stderr = [stderrBlock](std::string_view chunk) {
          @autoreleasepool {
            stderrBlock(nsstring_from_utf8(chunk));
          }
        };
      }
      const yacut::cli::CliResult cppRes = session->run_command(cmdUtf8, opts);
      YACutCLIResult* objcRes = [[YACutCLIResult alloc] initWithCppResult:cppRes];
      if (completionBlock != nil) {
        completionBlock(objcRes);
      }
    }
  });
  return task;
}

- (void)cancelAll {
  if (_session) {
    _session->cancel_all();
  }
}

- (void)close {
  if (_session) {
    _session->close();
  }
}

- (BOOL)closed {
  return (!_session || _session->is_closed()) ? YES : NO;
}

- (NSUInteger)activeCommandCount {
  return _session ? static_cast<NSUInteger>(_session->active_command_count()) : 0U;
}

+ (NSString*)commandReferenceMarkdown {
  return nsstring_from_utf8(yacut::cli::command_reference_markdown());
}

@end
