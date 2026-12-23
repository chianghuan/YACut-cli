// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

import android.view.Surface

internal object YACutNative {
    init {
        System.loadLibrary("yacut_jni")
    }

    internal fun interface RuntimeEventBridge {
        fun onRuntimeEvent(kind: Int, errorCode: Int, message: String)
    }

    internal fun interface PlayerProgressBridge {
        fun onPlayerProgress(snapshot: YACutPlaybackSnapshot)
    }

    internal fun interface ExportProgressBridge {
        fun onExportProgress(snapshot: YACutExportSnapshot)
    }

    internal interface CliStreamBridge {
        fun onStdout(chunk: String)
        fun onStderr(chunk: String)
    }

    internal class RawBgraFrame(
        val width: Int,
        val height: Int,
        val stride: Int,
        val expectedMs: Double,
        val actualMs: Double,
        val bgraBytes: ByteArray,
    )

    // ---- Probe & Presets ----

    @JvmStatic
    external fun nativeSdkVersion(): String

    @JvmStatic
    external fun nativeProbeMedia(path: String): YACutMediaInfo

    @JvmStatic
    external fun nativeListExportPresets(): Array<YACutExportPresetInfo>

    // ---- Editor ----

    @JvmStatic
    external fun nativeEditorCreate(
        resourceRoot: String,
        fpsNum: Int,
        fpsDen: Int,
        preferGpu: Boolean,
        workingPrecision: Int,
        workingColorSpace: Int,
        decodeSessionSoftLimit: Int,
        enableMetrics: Boolean,
    ): Long

    @JvmStatic
    external fun nativeEditorClose(handle: Long)

    @JvmStatic
    external fun nativeEditorLoad(handle: Long, draftJson: String): Array<String>

    @JvmStatic
    external fun nativeEditorUpdateParams(handle: Long, patchJson: String)

    @JvmStatic
    external fun nativeEditorRegisterEffectPackage(
        handle: Long,
        packageId: String,
        localPath: String,
    )

    @JvmStatic
    external fun nativeEditorUnregisterEffectPackage(handle: Long, packageId: String)

    @JvmStatic
    external fun nativeEditorClone(handle: Long): Long

    @JvmStatic
    external fun nativeEditorIsLoaded(handle: Long): Boolean

    @JvmStatic
    external fun nativeEditorDurationMs(handle: Long): Double

    @JvmStatic
    external fun nativeEditorCanvasWidth(handle: Long): Int

    @JvmStatic
    external fun nativeEditorCanvasHeight(handle: Long): Int

    @JvmStatic
    external fun nativeEditorFpsNum(handle: Long): Int

    @JvmStatic
    external fun nativeEditorFpsDen(handle: Long): Int

    @JvmStatic
    external fun nativeEditorWarnings(handle: Long): Array<String>

    @JvmStatic
    external fun nativeEditorCurrentTarget(handle: Long): Int

    @JvmStatic
    external fun nativeEditorUsingGpuRenderer(handle: Long): Boolean

    @JvmStatic
    external fun nativeEditorUsingVulkanSurface(handle: Long): Boolean

    @JvmStatic
    external fun nativeEditorPresentedFrames(handle: Long): Long

    @JvmStatic
    external fun nativeEditorHitTest(
        handle: Long,
        ms: Double,
        normX: Double,
        normY: Double,
    ): YACutClipBounds?

    @JvmStatic
    external fun nativeEditorQueryLayerBounds(
        handle: Long,
        ms: Double,
    ): Array<YACutClipBounds>

    @JvmStatic
    external fun nativeEditorDumpPlan(handle: Long, hasMs: Boolean, ms: Double): String

    @JvmStatic
    external fun nativeEditorAttachPlayer(
        handle: Long,
        isRetarget: Boolean,
        surface: Surface?,
        width: Int,
        height: Int,
        fpsNum: Int,
        fpsDen: Int,
        loop: Boolean,
        initialVolume: Float,
        initialMuted: Boolean,
        fillMode: Int,
        previewScale: Float,
        enableAudio: Boolean,
        allowSilentAudioFallback: Boolean,
    )

    @JvmStatic
    external fun nativeEditorAttachExporter(
        handle: Long,
        isRetarget: Boolean,
        outputPath: String,
        presetName: String?,
        containerFormat: String?,
        fpsNum: Int,
        fpsDen: Int,
        width: Int,
        height: Int,
        bitrateBps: Long,
        inMs: Double,
        outMs: Double,
        videoEnabled: Boolean,
        audioEnabled: Boolean,
        preferHardware: Boolean,
        fastStart: Boolean,
    )

    @JvmStatic
    external fun nativeEditorAttachGrabber(
        handle: Long,
        isRetarget: Boolean,
        preferredImageEncoder: String?,
    )

    @JvmStatic
    external fun nativeEditorDetachTarget(handle: Long)

    @JvmStatic
    external fun nativeEditorReleaseResources(handle: Long)

    @JvmStatic
    external fun nativeEditorSuspend(handle: Long, level: Int)

    @JvmStatic
    external fun nativeEditorResumePlayer(
        handle: Long,
        surface: Surface?,
        width: Int,
        height: Int,
        hasConfig: Boolean,
        fpsNum: Int,
        fpsDen: Int,
        loop: Boolean,
        initialVolume: Float,
        initialMuted: Boolean,
        fillMode: Int,
        previewScale: Float,
        enableAudio: Boolean,
        allowSilentAudioFallback: Boolean,
        resumePlayback: Boolean,
    )

    @JvmStatic
    external fun nativeEditorReplaceSurface(
        handle: Long,
        surface: Surface?,
        width: Int,
        height: Int,
    )

    @JvmStatic
    external fun nativeEditorResizeSurface(handle: Long, width: Int, height: Int)

    @JvmStatic
    external fun nativeEditorSetSurfaceFillMode(handle: Long, fillMode: Int)

    @JvmStatic
    external fun nativeEditorSetBackgrounded(handle: Long, backgrounded: Boolean)

    @JvmStatic
    external fun nativeEditorTrimMemory(handle: Long)

    @JvmStatic
    external fun nativeEditorSetRuntimeEventCallback(
        handle: Long,
        callback: RuntimeEventBridge?,
    )

    @JvmStatic
    external fun nativeEditorSetPerfMetricsEnabled(handle: Long, enabled: Boolean)

    @JvmStatic
    external fun nativeEditorPollPerfMetrics(handle: Long): Array<YACutPerfMetric>

    // ---- Player ----

    @JvmStatic
    external fun nativePlayerPrepare(handle: Long, ms: Double, waitReady: Boolean)

    @JvmStatic
    external fun nativePlayerPlay(handle: Long)

    @JvmStatic
    external fun nativePlayerPause(handle: Long)

    @JvmStatic
    external fun nativePlayerStop(handle: Long)

    @JvmStatic
    external fun nativePlayerSeek(handle: Long, ms: Double)

    @JvmStatic
    external fun nativePlayerBeginScrub(handle: Long)

    @JvmStatic
    external fun nativePlayerScrub(handle: Long, ms: Double, accuracy: Int)

    @JvmStatic
    external fun nativePlayerEndScrub(handle: Long, ms: Double, hasFinalPosition: Boolean)

    @JvmStatic
    external fun nativePlayerSetLooping(handle: Long, loop: Boolean)

    @JvmStatic
    external fun nativePlayerSetVolume(handle: Long, volume: Float)

    @JvmStatic
    external fun nativePlayerSetMuted(handle: Long, muted: Boolean)

    @JvmStatic
    external fun nativePlayerSetProgressCallback(
        handle: Long,
        callback: PlayerProgressBridge?,
    )

    @JvmStatic
    external fun nativePlayerSnapshot(handle: Long): YACutPlaybackSnapshot

    @JvmStatic
    external fun nativePlayerIsLooping(handle: Long): Boolean

    @JvmStatic
    external fun nativePlayerDurationMs(handle: Long): Double

    @JvmStatic
    external fun nativePlayerIsActive(handle: Long): Boolean

    @JvmStatic
    external fun nativePlayerIsSilentAudioFallback(handle: Long): Boolean

    // ---- Exporter & Checkpoint ----

    @JvmStatic
    external fun nativeCheckpointFromJson(json: String): YACutExportCheckpoint

    @JvmStatic
    external fun nativeDiscardCheckpoint(checkpointJson: String)

    @JvmStatic
    external fun nativeExporterSetProgressCallback(
        handle: Long,
        callback: ExportProgressBridge?,
    )

    @JvmStatic
    external fun nativeExporterStart(handle: Long, callback: ExportProgressBridge?)

    @JvmStatic
    external fun nativeExporterPauseAndCheckpoint(handle: Long): YACutExportCheckpoint

    @JvmStatic
    external fun nativeExporterStartFromCheckpoint(
        handle: Long,
        checkpointJson: String,
        callback: ExportProgressBridge?,
    )

    @JvmStatic
    external fun nativeExporterCancel(handle: Long)

    @JvmStatic
    external fun nativeExporterWaitForCompletion(handle: Long)

    @JvmStatic
    external fun nativeExporterSnapshot(handle: Long): YACutExportSnapshot

    @JvmStatic
    external fun nativeExporterIsActive(handle: Long): Boolean

    @JvmStatic
    external fun nativeExporterIsRunning(handle: Long): Boolean

    // ---- Grabber ----

    @JvmStatic
    external fun nativeGrabberIsActive(handle: Long): Boolean

    @JvmStatic
    external fun nativeGrabberIsBatchRunning(handle: Long): Boolean

    @JvmStatic
    external fun nativeGrabberGrabBgra(
        handle: Long,
        ptsMs: Double,
        width: Int,
        height: Int,
        fillMode: Int,
        alignEven: Boolean,
        keyframeOnly: Boolean,
    ): RawBgraFrame

    @JvmStatic
    external fun nativeGrabberSaveFrame(
        handle: Long,
        ptsMs: Double,
        outputPath: String,
        format: Int,
        quality: Int,
        width: Int,
        height: Int,
        fillMode: Int,
        alignEven: Boolean,
        keyframeOnly: Boolean,
    )

    @JvmStatic
    external fun nativeGrabberSaveContactSheet(
        handle: Long,
        outputPath: String,
        columns: Int,
        rows: Int,
        cellWidth: Int,
        drawTimecode: Boolean,
    )

    @JvmStatic
    external fun nativeGrabberCancelBatch(handle: Long)

    @JvmStatic
    external fun nativeGrabberWaitBatch(handle: Long)

    // ---- In-Process CLI Session ----

    @JvmStatic
    external fun nativeCliCommandReferenceMarkdown(): String

    @JvmStatic
    external fun nativeCliCreateCancelSource(): Long

    @JvmStatic
    external fun nativeCliCancelSource(handle: Long)

    @JvmStatic
    external fun nativeCliReleaseCancelSource(handle: Long)

    @JvmStatic
    external fun nativeCliSessionCreate(
        workingDir: String,
        sandboxRoot: String,
        defaultJson: Boolean,
    ): Long

    @JvmStatic
    external fun nativeCliSessionClose(handle: Long)

    @JvmStatic
    external fun nativeCliSessionCancelAll(handle: Long)

    @JvmStatic
    external fun nativeCliSessionIsClosed(handle: Long): Boolean

    @JvmStatic
    external fun nativeCliSessionActiveCount(handle: Long): Int

    @JvmStatic
    external fun nativeCliSessionRunCommand(
        sessionHandle: Long,
        commandLine: String,
        cancelHandle: Long,
        streamBridge: CliStreamBridge?,
    ): YACutCliResult
}
