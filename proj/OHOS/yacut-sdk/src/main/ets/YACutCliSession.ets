// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import nativeYacut from 'libyacut_napi.so';

/**
 * CLI command exit code (1:1 with C++ `yacut::cli::ExitCode`, Android `YACutCliExitCode`, iOS `YACutCLIExitCode`).
 */
export enum YACutCliExitCode {
  OK = 0,
  RUNTIME_ERROR = 1,
  USAGE_ERROR = 2,
  VALIDATION_ERROR = 3,
  CANCELLED = 4
}

export interface YACutCliSessionConfig {
  /** Base directory for resolving relative paths (never mutates process-wide cwd). */
  workingDir?: string;
  /** Optional root directory restricting all file I/O; empty disables sandbox checks. */
  sandboxRoot?: string;
  /** When true, defaults to JSON output mode (equivalent to passing `--json`). */
  defaultJson?: boolean;
}

export interface YACutCliResult {
  exitCode: YACutCliExitCode;
  stdoutText: string;
  stderrText: string;
  ok: boolean;
}

export interface YACutCliExecuteOptions {
  cancelToken?: YACutCliCancelToken;
  onStdout?: (chunk: string) => void;
  onStderr?: (chunk: string) => void;
}

/**
 * Thread-safe cancellation token for a single CLI command execution.
 */
export class YACutCliCancelToken {
  private cancelledFlag: boolean = false;
  private boundHandle: number = 0;

  get isCancelled(): boolean {
    return this.cancelledFlag;
  }

  cancel(): void {
    this.cancelledFlag = true;
    if (this.boundHandle !== 0) {
      nativeYacut.cliCancelSource(this.boundHandle);
    }
  }

  bindNativeHandle(handle: number): void {
    this.boundHandle = handle;
    if (this.cancelledFlag && handle !== 0) {
      nativeYacut.cliCancelSource(handle);
    }
  }

  unbindNativeHandle(handle: number): void {
    if (this.boundHandle === handle) {
      this.boundHandle = 0;
    }
  }
}

/**
 * Lightweight, thread-safe embedded CLI session (mirrors C++ `yacut::cli::CliSession`,
 * Android `YACutCliSession`, and iOS `YACutCLISession`).
 */
export class YACutCliSession {
  private handleValue: number;

  private constructor(handle: number) {
    this.handleValue = handle;
  }

  static create(config?: YACutCliSessionConfig): YACutCliSession {
    const h = nativeYacut.cliSessionCreate(config);
    return new YACutCliSession(h);
  }

  /** Built-in Markdown reference suitable for injecting into an Agent's Tool Description / System Prompt. */
  static commandReferenceMarkdown(): string {
    return nativeYacut.cliCommandReferenceMarkdown();
  }

  get isClosed(): boolean {
    return this.handleValue === 0 || nativeYacut.cliSessionIsClosed(this.handleValue);
  }

  get activeCommandCount(): number {
    return this.handleValue !== 0 ? nativeYacut.cliSessionActiveCount(this.handleValue) : 0;
  }

  /**
   * Executes a CLI command synchronously on the calling thread.
   * For long-running commands (e.g. `export`), prefer {@link executeAsync}.
   */
  execute(commandLine: string, options?: YACutCliExecuteOptions): YACutCliResult {
    if (this.handleValue === 0) {
      return {
        exitCode: YACutCliExitCode.CANCELLED,
        stdoutText: '',
        stderrText: 'Error [session_closed]: CLI session is closed\n',
        ok: false
      };
    }
    const cancelHandle = nativeYacut.cliCreateCancelSource();
    options?.cancelToken?.bindNativeHandle(cancelHandle);
    try {
      const raw = nativeYacut.cliSessionExecute(
        this.handleValue,
        commandLine,
        cancelHandle,
        options?.onStdout ?? null,
        options?.onStderr ?? null
      );
      const exitCode = raw.exitCode as YACutCliExitCode;
      return {
        exitCode,
        stdoutText: raw.stdoutText,
        stderrText: raw.stderrText,
        ok: exitCode === YACutCliExitCode.OK
      };
    } finally {
      options?.cancelToken?.unbindNativeHandle(cancelHandle);
      nativeYacut.cliReleaseCancelSource(cancelHandle);
    }
  }

  /**
   * Executes a CLI command asynchronously on a native worker thread with NDJSON/text streaming
   * callbacks marshaled safely back to the ArkTS event loop via `napi_threadsafe_function`.
   */
  async executeAsync(
    commandLine: string,
    options?: YACutCliExecuteOptions
  ): Promise<YACutCliResult> {
    if (this.handleValue === 0) {
      return {
        exitCode: YACutCliExitCode.CANCELLED,
        stdoutText: '',
        stderrText: 'Error [session_closed]: CLI session is closed\n',
        ok: false
      };
    }
    const cancelHandle = nativeYacut.cliCreateCancelSource();
    options?.cancelToken?.bindNativeHandle(cancelHandle);
    try {
      const raw = await nativeYacut.cliSessionExecuteAsync(
        this.handleValue,
        commandLine,
        cancelHandle,
        options?.onStdout ?? null,
        options?.onStderr ?? null
      );
      const exitCode = raw.exitCode as YACutCliExitCode;
      return {
        exitCode,
        stdoutText: raw.stdoutText,
        stderrText: raw.stderrText,
        ok: exitCode === YACutCliExitCode.OK
      };
    } finally {
      options?.cancelToken?.unbindNativeHandle(cancelHandle);
      nativeYacut.cliReleaseCancelSource(cancelHandle);
    }
  }

  /** Cancels all in-flight commands in this session; the session remains open for future commands. */
  cancelAll(): void {
    if (this.handleValue !== 0) {
      nativeYacut.cliSessionCancelAll(this.handleValue);
    }
  }

  /** Closes the session (idempotent, non-blocking): rejects new commands and cancels all in-flight work. */
  close(): void {
    const h = this.handleValue;
    this.handleValue = 0;
    if (h !== 0) {
      nativeYacut.cliSessionClose(h);
    }
  }

  /** Alias for {@link close}. */
  destroy(): void {
    this.close();
  }
}
