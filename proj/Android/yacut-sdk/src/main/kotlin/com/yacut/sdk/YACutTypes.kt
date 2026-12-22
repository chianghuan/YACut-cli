// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

/**
 * Unified SDK error codes matching iOS `YACutErrorCode` and C++ `yacut::core::ErrorCode`.
 */
enum class YACutErrorCode(val code: Int) {
    OK(0),
    INVALID_ARGUMENT(1),
    NOT_FOUND(2),
    NOT_READY(3),
    CANCELLED(4),
    PARSE_ERROR(5),
    CONTAINER_OPEN_FAILED(6),
    DECODE_FAILED(7),
    RENDER_FAILED(8),
    ENCODE_FAILED(9),
    MUX_FAILED(10),
    AUDIO_FAILED(11),
    IO_FAILED(12),
    UNSUPPORTED(13),
    INTERNAL(14),
    SESSION_INVALIDATED(15),
    SURFACE_LOST(16),
    DEVICE_LOST(17);

    companion object {
        @JvmStatic
        fun fromCode(code: Int): YACutErrorCode =
            entries.firstOrNull { it.code == code } ?: INTERNAL
    }
}

/**
 * Exception thrown by YACut SDK methods when a native operation fails.
 */
class YACutException(
    val code: YACutErrorCode,
    override val message: String,
    val rawErrorCode: Int = 0,
) : RuntimeException(message)

enum class YACutFillMode(internal val nativeValue: Int) {
    ASPECT_FIT(0),
    ASPECT_FILL(1),
    STRETCH(2);

    internal companion object {
        fun fromNative(value: Int): YACutFillMode =
            entries.firstOrNull { it.nativeValue == value } ?: ASPECT_FIT
    }
}

enum class YACutWorkingPrecision(internal val nativeValue: Int) {
    AUTO_DETECT(0),
    BIT8(1),
    FLOAT16(2),
}

enum class YACutWorkingColorSpace(internal val nativeValue: Int) {
    BT709_SDR(0),
    DISPLAY_P3(1),
    BT2020_HDR(2),
    ACES_CG(3),
}

enum class YACutEditorTarget(internal val nativeValue: Int) {
    NONE(0),
    PLAYER(1),
    EXPORTER(2),
    GRABBER(3);

    internal companion object {
        fun fromNative(value: Int): YACutEditorTarget =
            entries.firstOrNull { it.nativeValue == value } ?: NONE
    }
}

/**
 * Editor initialization configuration (mirrors C++ `EditorConfig` / iOS `YACutEditorConfig`).
 */
data class YACutEditorConfig(
    val resourceRoot: String = ".",
    val fpsNum: Int = 30,
    val fpsDen: Int = 1,
    val preferGpu: Boolean = true,
    val workingPrecision: YACutWorkingPrecision = YACutWorkingPrecision.AUTO_DETECT,
    val workingColorSpace: YACutWorkingColorSpace = YACutWorkingColorSpace.BT709_SDR,
    val decodeSessionSoftLimit: Int = 12,
    val enableMetrics: Boolean = false,
)

/**
 * Normalized bounding box of a clip layer on the canvas (mirrors iOS `YACutClipBounds`).
 */
data class YACutClipBounds(
    val trackId: String,
    val clipId: String,
    val layer: Int,
    val normX: Double,
    val normY: Double,
    val normWidth: Double,
    val normHeight: Double,
)

/**
 * Preview player attachment configuration (mirrors C++ `PlayerConfig` / iOS `YACutPlayerConfig`).
 */
data class YACutPlayerConfig(
    val fpsNum: Int = 0,
    val fpsDen: Int = 0,
    val loop: Boolean = false,
    val initialVolume: Float = 1.0f,
    val initialMuted: Boolean = false,
    val fillMode: YACutFillMode = YACutFillMode.ASPECT_FIT,
    val previewScale: Float = 1.0f,
    val enableAudio: Boolean = true,
    val allowSilentAudioFallback: Boolean = true,
)

enum class YACutPlayerState(internal val nativeValue: Int) {
    STOPPED(0),
    PLAYING(1),
    PAUSED(2),
    SCRUBBING(3),
    END_OF_STREAM(4),
    ERROR(5);

    internal companion object {
        fun fromNative(value: Int): YACutPlayerState =
            entries.firstOrNull { it.nativeValue == value } ?: STOPPED
    }
}

/**
 * Immutable playback transport snapshot (mirrors iOS `YACutTransportSnapshot` + extended telemetry).
 */
data class YACutPlaybackSnapshot(
    val state: YACutPlayerState = YACutPlayerState.STOPPED,
    val playheadMs: Double = 0.0,
    val durationMs: Double = 0.0,
    val progress: Double = 0.0,
    val speed: Double = 1.0,
    val epoch: Long = 0L,
    val looping: Boolean = false,
    val volume: Float = 1.0f,
    val muted: Boolean = false,
    val presentedFrames: Long = 0L,
    val droppedFrames: Long = 0L,
    val lastError: YACutErrorCode = YACutErrorCode.OK,
)

enum class YACutScrubAccuracy(internal val nativeValue: Int) {
    AUTO_VELOCITY(0),
    FAST_KEYFRAME(1),
    EXACT(2),
}

enum class YACutExportState(internal val nativeValue: Int) {
    IDLE(0),
    RUNNING(1),
    COMPLETED(2),
    CANCELLED(3),
    FAILED(4),
    PAUSED(5);

    internal companion object {
        fun fromNative(value: Int): YACutExportState =
            entries.firstOrNull { it.nativeValue == value } ?: IDLE
    }
}

/**
 * Offline export configuration (mirrors C++ `ExportConfig` / iOS `YACutExportConfig`).
 */
data class YACutExportConfig(
    val outputPath: String,
    val presetName: String? = null,
    val containerFormat: String? = null,
    val fpsNum: Int = 0,
    val fpsDen: Int = 0,
    val width: Int = 0,
    val height: Int = 0,
    val bitrateBps: Long = 0L,
    val inMs: Double = 0.0,
    val outMs: Double = 0.0,
    val videoEnabled: Boolean = true,
    val audioEnabled: Boolean = true,
    val preferHardware: Boolean = true,
    val fastStart: Boolean = true,
) {
    companion object {
        fun withOutputPath(outputPath: String): YACutExportConfig =
            YACutExportConfig(outputPath = outputPath)

        fun withPreset(presetName: String, outputPath: String): YACutExportConfig =
            YACutExportConfig(outputPath = outputPath, presetName = presetName)
    }
}

/**
 * Read-only export progress snapshot (mirrors C++ `ExportSnapshot` / iOS `YACutExportSnapshot`).
 */
data class YACutExportSnapshot(
    val state: YACutExportState = YACutExportState.IDLE,
    val progress: Double = 0.0,
    val exportedPtsMs: Double = 0.0,
    val exportDurationMs: Double = 0.0,
    val draftDurationMs: Double = 0.0,
    val committedFrames: Long = 0L,
    val totalFrames: Long = 0L,
    val bytesWritten: Long = 0L,
    val activeVideoBackend: String = "",
    val activeAudioBackend: String = "",
    val errorCode: YACutErrorCode = YACutErrorCode.OK,
    val errorMessage: String? = null,
)

/**
 * Export delivery preset metadata (mirrors C++ `ExportPresetInfo` / iOS `YACutExportPresetInfo`).
 */
data class YACutExportPresetInfo(
    val id: String,
    val label: String,
    val group: String,
    val description: String,
    val containerFormat: String,
    val width: Int,
    val height: Int,
    val videoBitrateBps: Long,
    val audioBitrateBps: Long,
    val targetLufs: Float?,
) {
    val name: String get() = id
    val hasTargetLufs: Boolean get() = targetLufs != null
}

enum class YACutGrabFormat(internal val nativeValue: Int) {
    PNG(0),
    JPEG(1),
    BMP(2),
    WEBP(3),
}

data class YACutGrabOptions(
    val width: Int = 0,
    val height: Int = 0,
    val fillMode: YACutFillMode = YACutFillMode.ASPECT_FIT,
    val alignEven: Boolean = false,
    val keyframeOnly: Boolean = false,
)

data class YACutGrabResult(
    val width: Int,
    val height: Int,
    val ptsMs: Double,
    val actualPtsMs: Double,
    val bytes: ByteArray,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is YACutGrabResult) return false
        return width == other.width &&
            height == other.height &&
            ptsMs == other.ptsMs &&
            actualPtsMs == other.actualPtsMs &&
            bytes.contentEquals(other.bytes)
    }

    override fun hashCode(): Int {
        var result = width
        result = 31 * result + height
        result = 31 * result + ptsMs.hashCode()
        result = 31 * result + actualPtsMs.hashCode()
        result = 31 * result + bytes.contentHashCode()
        return result
    }
}

enum class YACutMediaKind(internal val nativeValue: Int) {
    UNKNOWN(0),
    VIDEO(1),
    AUDIO(2),
    IMAGE(3);

    internal companion object {
        fun fromNative(value: Int): YACutMediaKind =
            entries.firstOrNull { it.nativeValue == value } ?: UNKNOWN
    }
}

/**
 * Probed media file metadata (mirrors C++ `MediaProbe` / iOS `YACutMediaProbeResult`).
 */
data class YACutMediaInfo(
    val kind: YACutMediaKind = YACutMediaKind.UNKNOWN,
    val containerFormat: String = "",
    val fileSizeBytes: Long = 0L,
    val bitrateBps: Long = 0L,
    val durationMs: Double = 0.0,
    val width: Int = 0,
    val height: Int = 0,
    val fpsNum: Int = 0,
    val fpsDen: Int = 1,
    val hasVideo: Boolean = false,
    val hasAudio: Boolean = false,
    val hasSubtitles: Boolean = false,
    val videoCodec: String = "",
    val audioCodec: String = "",
    val audioSampleRate: Int = 0,
    val audioChannels: Int = 0,
    val isHdr: Boolean = false,
    val rotationCw: Int = 0,
) {
    val fps: Double
        get() = if (fpsNum > 0 && fpsDen > 0) fpsNum.toDouble() / fpsDen.toDouble() else 0.0
}

/**
 * Per-node 1-second rolling performance metric snapshot in milliseconds (mirrors iOS `YACutPerfMetric`).
 */
data class YACutPerfMetric(
    val name: String,
    val p50Ms: Double,
    val p95Ms: Double,
    val sampleCount: Int,
    val hasPresent: Boolean,
    val presentP50Ms: Double,
    val presentP95Ms: Double,
)

enum class YACutSuspendLevel(internal val nativeValue: Int) {
    /** Stop playback pump/audio, detach surface, trim transient GPU caches; keep warm decode pipelines. */
    LIGHT(0),

    /** Record playhead bookmark & intent, release all decoders/GPU renderer/pools for minimum RAM. */
    DEEP(1),
}

enum class YACutRuntimeEventKind(internal val nativeValue: Int) {
    SURFACE_LOST(0),
    DEVICE_LOST(1),
    AUDIO_FALLBACK_SILENT(2),
    AUDIO_RECOVERED(3),
    EXPORT_SUSPENDED(4);

    internal companion object {
        fun fromNative(value: Int): YACutRuntimeEventKind =
            entries.firstOrNull { it.nativeValue == value } ?: SURFACE_LOST
    }
}

/**
 * Engine runtime lifecycle/fault notification (dispatched asynchronously on the Main Looper).
 */
data class YACutRuntimeEvent(
    val kind: YACutRuntimeEventKind,
    val errorCode: YACutErrorCode = YACutErrorCode.OK,
    val message: String = "",
)

/**
 * Persistable export checkpoint for pause/resume across backgrounding or process death
 * (mirrors C++ `ExportCheckpoint` / iOS `YACutExportCheckpoint`).
 */
class YACutExportCheckpoint internal constructor(
    val schemaVersion: Int,
    val outputPath: String,
    val stagingDir: String,
    val draftFingerprint: String,
    val nextVideoFrameIndex: Long,
    val totalVideoFrames: Long,
    val nextAudioSample: Long,
    val audioPcmFrames: Long,
    val hasMeasuredLufs: Boolean,
    val measuredLufs: Double,
    val segmentPaths: List<String>,
    val exportInMs: Double,
    val exportOutMs: Double,
    val isValid: Boolean,
    private val rawJson: String,
) {
    val progress: Double
        get() = if (totalVideoFrames > 0L) {
            (nextVideoFrameIndex.toDouble() / totalVideoFrames.toDouble()).coerceIn(0.0, 1.0)
        } else {
            0.0
        }

    fun toJson(): String = rawJson

    companion object {
        @JvmStatic
        @Throws(YACutException::class)
        fun fromJson(json: String): YACutExportCheckpoint {
            if (json.isEmpty()) {
                throw YACutException(YACutErrorCode.INVALID_ARGUMENT, "Export checkpoint JSON is empty")
            }
            return YACutNative.nativeCheckpointFromJson(json)
        }
    }
}
