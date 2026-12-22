// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

/**
 * Control plane 2: offline export controller with pause/checkpoint resume support
 * (lifetime-bound to its owning [YACutEditor]).
 * Mirrors iOS `YACutExporter` and C++ `yacut::editor::YACutExporter`.
 */
class YACutExporter internal constructor(private val editor: YACutEditor) {

    /** Registers or clears an export progress listener (dispatched on the Main Looper). */
    fun setProgressListener(listener: ((YACutExportSnapshot) -> Unit)?) {
        val h = editor.handle.get()
        if (h == 0L) return
        YACutNative.nativeExporterSetProgressCallback(h, wrapProgress(listener))
    }

    /** Starts offline export asynchronously; optional [onProgress] updates the progress listener. */
    @Throws(YACutException::class)
    fun start(onProgress: ((YACutExportSnapshot) -> Unit)? = null) {
        YACutNative.nativeExporterStart(editor.requireHandle(), wrapProgress(onProgress))
    }

    /**
     * Drains the encoder at the current frame boundary, seals completed segments, releases
     * codec/GPU export resources, and returns a persistable [YACutExportCheckpoint].
     * Do NOT invoke synchronously from inside an export progress callback.
     */
    @Throws(YACutException::class)
    fun pauseAndCheckpoint(): YACutExportCheckpoint =
        YACutNative.nativeExporterPauseAndCheckpoint(editor.requireHandle())

    /** Resumes an export asynchronously from a persisted [YACutExportCheckpoint]. */
    @Throws(YACutException::class)
    fun startFromCheckpoint(
        checkpoint: YACutExportCheckpoint,
        onProgress: ((YACutExportSnapshot) -> Unit)? = null,
    ) {
        YACutNative.nativeExporterStartFromCheckpoint(
            editor.requireHandle(),
            checkpoint.toJson(),
            wrapProgress(onProgress),
        )
    }

    /** Requests cancellation of the active export job. */
    @Throws(YACutException::class)
    fun cancel() {
        YACutNative.nativeExporterCancel(editor.requireHandle())
    }

    /**
     * Blocks until export reaches a terminal or paused state.
     * Call on a background thread; never call from the Main Thread or a progress callback.
     */
    @Throws(YACutException::class)
    fun waitForCompletion() {
        YACutNative.nativeExporterWaitForCompletion(editor.requireHandle())
    }

    val snapshot: YACutExportSnapshot
        get() {
            val h = editor.handle.get()
            return if (h != 0L) YACutNative.nativeExporterSnapshot(h) else YACutExportSnapshot()
        }

    val isActive: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativeExporterIsActive(h)
        }

    val isRunning: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativeExporterIsRunning(h)
        }

    private fun wrapProgress(
        listener: ((YACutExportSnapshot) -> Unit)?,
    ): YACutNative.ExportProgressBridge? {
        if (listener == null) return null
        return YACutNative.ExportProgressBridge { snap ->
            editor.mainHandler.post { listener(snap) }
        }
    }

    companion object {
        /** Discards an unfinished checkpoint and deletes its temporary staging files safely. */
        @JvmStatic
        fun discardCheckpoint(checkpoint: YACutExportCheckpoint) {
            YACutNative.nativeDiscardCheckpoint(checkpoint.toJson())
        }
    }
}
