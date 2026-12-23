// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * CLI command exit code (1:1 with C++ `yacut::cli::ExitCode` and desktop `yacut` binary).
 */
enum class YACutCliExitCode(val code: Int) {
    OK(0),
    RUNTIME_ERROR(1),
    USAGE_ERROR(2),
    VALIDATION_ERROR(3),
    CANCELLED(4),
    ;

    companion object {
        @JvmStatic
        fun fromCode(code: Int): YACutCliExitCode =
            entries.firstOrNull { it.code == code } ?: RUNTIME_ERROR
    }
}

/**
 * Session-level configuration for [YACutCliSession] (suitable for per-conversation Agent isolation).
 */
data class YACutCliSessionConfig(
    /** Base directory for resolving relative paths (never mutates process-wide cwd). */
    val workingDir: String = "",
    /** Optional root directory restricting all file I/O; empty disables sandbox checks. */
    val sandboxRoot: String = "",
    /** When true, defaults to JSON output mode (equivalent to passing `--json`). */
    val defaultJson: Boolean = false,
)

/**
 * Result of a single in-process CLI command invocation.
 */
data class YACutCliResult(
    val exitCode: YACutCliExitCode,
    val stdoutText: String,
    val stderrText: String,
) {
    val ok: Boolean
        get() = exitCode == YACutCliExitCode.OK
}

/**
 * Thread-safe cancellation token for a single [YACutCliSession.runCommand] invocation.
 */
class YACutCliCancelToken {
    private val cancelled = AtomicBoolean(false)
    private val boundHandle = AtomicLong(0L)

    val isCancelled: Boolean
        get() = cancelled.get()

    /** Signals cancellation (idempotent, thread-safe, non-blocking). */
    fun cancel() {
        cancelled.set(true)
        val handle = boundHandle.get()
        if (handle != 0L) {
            YACutNative.nativeCliCancelSource(handle)
        }
    }

    internal fun bindNativeHandle(handle: Long) {
        boundHandle.set(handle)
        if (cancelled.get() && handle != 0L) {
            YACutNative.nativeCliCancelSource(handle)
        }
    }

    internal fun unbindNativeHandle(handle: Long) {
        boundHandle.compareAndSet(handle, 0L)
    }
}

/**
 * Lightweight, thread-safe CLI session instance (mirrors C++ `yacut::cli::CliSession` / iOS `YACutCLISession`).
 *
 * - Safe for concurrent [runCommand] / [cancelAll] / [close] across threads.
 * - [close] is non-blocking and UAF-safe: it marks the session closed, unregisters its JNI handle,
 *   and broadcasts cancellation to all in-flight commands without blocking the calling thread.
 */
class YACutCliSession private constructor(nativeHandleValue: Long) : AutoCloseable {
    private val handle = AtomicLong(nativeHandleValue)

    val isClosed: Boolean
        get() {
            val h = handle.get()
            return h == 0L || YACutNative.nativeCliSessionIsClosed(h)
        }

    val activeCommandCount: Int
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeCliSessionActiveCount(h) else 0
        }

    /**
     * Executes an in-memory command-line string on the calling thread (call from a background thread
     * for long-running commands such as `export`).
     */
    fun runCommand(
        commandLine: String,
        cancelToken: YACutCliCancelToken? = null,
        onStdout: ((String) -> Unit)? = null,
        onStderr: ((String) -> Unit)? = null,
    ): YACutCliResult {
        val sessionHandle = handle.get()
        if (sessionHandle == 0L) {
            return YACutCliResult(
                YACutCliExitCode.CANCELLED,
                "",
                "Error [session_closed]: CLI session is closed\n",
            )
        }
        val cancelHandle = YACutNative.nativeCliCreateCancelSource()
        cancelToken?.bindNativeHandle(cancelHandle)
        try {
            val bridge = if (onStdout == null && onStderr == null) {
                null
            } else {
                object : YACutNative.CliStreamBridge {
                    override fun onStdout(chunk: String) {
                        onStdout?.invoke(chunk)
                    }

                    override fun onStderr(chunk: String) {
                        onStderr?.invoke(chunk)
                    }
                }
            }
            return YACutNative.nativeCliSessionRunCommand(
                sessionHandle,
                commandLine,
                cancelHandle,
                bridge,
            )
        } finally {
            cancelToken?.unbindNativeHandle(cancelHandle)
            YACutNative.nativeCliReleaseCancelSource(cancelHandle)
        }
    }

    /** Cancels all in-flight commands in this session; the session remains open for future commands. */
    fun cancelAll() {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeCliSessionCancelAll(h)
        }
    }

    /**
     * Closes the session (idempotent, non-blocking, thread-safe): rejects future commands and
     * cancels all currently active commands.
     */
    override fun close() {
        val h = handle.getAndSet(0L)
        if (h != 0L) {
            YACutNative.nativeCliSessionClose(h)
        }
    }

    companion object {
        @JvmStatic
        fun create(config: YACutCliSessionConfig = YACutCliSessionConfig()): YACutCliSession {
            val h = YACutNative.nativeCliSessionCreate(
                config.workingDir,
                config.sandboxRoot,
                config.defaultJson,
            )
            return YACutCliSession(h)
        }

        /** Built-in Markdown reference suitable for injecting into an Agent's tool prompt. */
        @JvmStatic
        fun commandReferenceMarkdown(): String = YACutNative.nativeCliCommandReferenceMarkdown()
    }
}
