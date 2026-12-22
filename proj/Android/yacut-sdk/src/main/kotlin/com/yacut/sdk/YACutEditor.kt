// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

import android.os.Handler
import android.os.Looper
import android.view.Surface
import java.util.concurrent.atomic.AtomicLong

/**
 * Top-level editor controller (mirrors C++ `YACutEditor` / iOS `YACutEditor`).
 *
 * Manages draft loading, hot parameter updates, lightweight cloning, and attaching/retargeting
 * the three lifetime-stable control planes: [player], [exporter], and [grabber].
 */
class YACutEditor private constructor(nativeHandleValue: Long) : AutoCloseable {
    internal val handle = AtomicLong(nativeHandleValue)
    internal val mainHandler = Handler(Looper.getMainLooper())

    /** Lifetime-stable preview playback control plane. */
    val player: YACutPlayer = YACutPlayer(this)

    /** Lifetime-stable offline export control plane. */
    val exporter: YACutExporter = YACutExporter(this)

    /** Lifetime-stable timeline frame-grabber control plane. */
    val grabber: YACutGrabber = YACutGrabber(this)

    /** True once [close] has been invoked. */
    val isClosed: Boolean
        get() = handle.get() == 0L

    // ---- Draft & Hot-Update ----

    /** Loads or incrementally updates a draft JSON and returns any non-fatal warnings. */
    @Throws(YACutException::class)
    fun load(draftJson: String): List<String> {
        if (draftJson.isEmpty()) {
            throw YACutException(YACutErrorCode.INVALID_ARGUMENT, "Draft JSON is empty")
        }
        return YACutNative.nativeEditorLoad(requireHandle(), draftJson).toList()
    }

    /** Applies an L1 parameter patch JSON without rebuilding the decode/render graph. */
    @Throws(YACutException::class)
    fun updateParams(patchJson: String) {
        if (patchJson.isEmpty()) {
            throw YACutException(YACutErrorCode.INVALID_ARGUMENT, "Params patch JSON is empty")
        }
        YACutNative.nativeEditorUpdateParams(requireHandle(), patchJson)
    }

    /** Registers a logical `.yafx` effect package path shared across targets and clones. */
    @Throws(YACutException::class)
    fun registerEffectPackage(packageId: String, localPath: String) {
        YACutNative.nativeEditorRegisterEffectPackage(requireHandle(), packageId, localPath)
    }

    /** Unregisters a previously registered effect package. */
    fun unregisterEffectPackage(packageId: String) {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorUnregisterEffectPackage(h, packageId)
        }
    }

    /** Creates a lightweight clone sharing draft topology/params for concurrent background export. */
    @Throws(YACutException::class)
    fun cloneEditor(): YACutEditor {
        val clonedHandle = YACutNative.nativeEditorClone(requireHandle())
        return YACutEditor(clonedHandle)
    }

    // ---- Read-Only Metadata ----

    val isLoaded: Boolean
        get() {
            val h = handle.get()
            return h != 0L && YACutNative.nativeEditorIsLoaded(h)
        }

    val durationMs: Double
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorDurationMs(h) else 0.0
        }

    val canvasWidth: Int
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorCanvasWidth(h) else 0
        }

    val canvasHeight: Int
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorCanvasHeight(h) else 0
        }

    val fpsNum: Int
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorFpsNum(h) else 30
        }

    val fpsDen: Int
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorFpsDen(h) else 1
        }

    val warnings: List<String>
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorWarnings(h).toList() else emptyList()
        }

    val currentTarget: YACutEditorTarget
        get() {
            val h = handle.get()
            return if (h != 0L) {
                YACutEditorTarget.fromNative(YACutNative.nativeEditorCurrentTarget(h))
            } else {
                YACutEditorTarget.NONE
            }
        }

    val usingGpuRenderer: Boolean
        get() {
            val h = handle.get()
            return h != 0L && YACutNative.nativeEditorUsingGpuRenderer(h)
        }

    val usingVulkanSurface: Boolean
        get() {
            val h = handle.get()
            return h != 0L && YACutNative.nativeEditorUsingVulkanSurface(h)
        }

    val presentedFrames: Long
        get() {
            val h = handle.get()
            return if (h != 0L) YACutNative.nativeEditorPresentedFrames(h) else 0L
        }

    // ---- Geometry Hit-Test & Debug Plan Dump ----

    fun hitTest(ms: Double, normX: Double, normY: Double): YACutClipBounds? {
        val h = handle.get()
        return if (h != 0L) YACutNative.nativeEditorHitTest(h, ms, normX, normY) else null
    }

    fun queryLayerBounds(ms: Double): List<YACutClipBounds> {
        val h = handle.get()
        return if (h != 0L) YACutNative.nativeEditorQueryLayerBounds(h, ms).toList() else emptyList()
    }

    fun dumpPlan(): String {
        val h = handle.get()
        return if (h != 0L) YACutNative.nativeEditorDumpPlan(h, false, 0.0) else ""
    }

    fun dumpPlan(ms: Double): String {
        val h = handle.get()
        return if (h != 0L) YACutNative.nativeEditorDumpPlan(h, true, ms) else ""
    }

    // ---- Target Attachment / Retargeting / Lifecycle ----

    @Throws(YACutException::class)
    fun attachPlayer(
        surface: Surface?,
        width: Int,
        height: Int,
        config: YACutPlayerConfig = YACutPlayerConfig(),
    ) {
        attachOrRetargetPlayer(isRetarget = false, surface = surface, width = width, height = height, config = config)
    }

    @Throws(YACutException::class)
    fun retargetToPlayer(
        surface: Surface?,
        width: Int,
        height: Int,
        config: YACutPlayerConfig = YACutPlayerConfig(),
    ) {
        attachOrRetargetPlayer(isRetarget = true, surface = surface, width = width, height = height, config = config)
    }

    private fun attachOrRetargetPlayer(
        isRetarget: Boolean,
        surface: Surface?,
        width: Int,
        height: Int,
        config: YACutPlayerConfig,
    ) {
        YACutNative.nativeEditorAttachPlayer(
            handle = requireHandle(),
            isRetarget = isRetarget,
            surface = surface,
            width = width,
            height = height,
            fpsNum = config.fpsNum,
            fpsDen = config.fpsDen,
            loop = config.loop,
            initialVolume = config.initialVolume,
            initialMuted = config.initialMuted,
            fillMode = config.fillMode.nativeValue,
            previewScale = config.previewScale,
            enableAudio = config.enableAudio,
            allowSilentAudioFallback = config.allowSilentAudioFallback,
        )
    }

    @Throws(YACutException::class)
    fun attachExporter(config: YACutExportConfig) {
        attachOrRetargetExporter(isRetarget = false, config = config)
    }

    @Throws(YACutException::class)
    fun retargetToExporter(config: YACutExportConfig) {
        attachOrRetargetExporter(isRetarget = true, config = config)
    }

    private fun attachOrRetargetExporter(isRetarget: Boolean, config: YACutExportConfig) {
        YACutNative.nativeEditorAttachExporter(
            handle = requireHandle(),
            isRetarget = isRetarget,
            outputPath = config.outputPath,
            presetName = config.presetName,
            containerFormat = config.containerFormat,
            fpsNum = config.fpsNum,
            fpsDen = config.fpsDen,
            width = config.width,
            height = config.height,
            bitrateBps = config.bitrateBps,
            inMs = config.inMs,
            outMs = config.outMs,
            videoEnabled = config.videoEnabled,
            audioEnabled = config.audioEnabled,
            preferHardware = config.preferHardware,
            fastStart = config.fastStart,
        )
    }

    @Throws(YACutException::class)
    fun attachGrabber(preferredImageEncoder: String? = null) {
        YACutNative.nativeEditorAttachGrabber(
            handle = requireHandle(),
            isRetarget = false,
            preferredImageEncoder = preferredImageEncoder,
        )
    }

    @Throws(YACutException::class)
    fun retargetToGrabber(preferredImageEncoder: String? = null) {
        YACutNative.nativeEditorAttachGrabber(
            handle = requireHandle(),
            isRetarget = true,
            preferredImageEncoder = preferredImageEncoder,
        )
    }

    @Throws(YACutException::class)
    fun detachTarget() {
        YACutNative.nativeEditorDetachTarget(requireHandle())
    }

    @Throws(YACutException::class)
    fun releaseResources() {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorReleaseResources(h)
        }
    }

    /**
     * Suspends playback/rendering cleanly, preserving playhead bookmark and play intent.
     * Idempotent and safe to call repeatedly.
     */
    @Throws(YACutException::class)
    fun suspend(level: YACutSuspendLevel = YACutSuspendLevel.LIGHT) {
        YACutNative.nativeEditorSuspend(requireHandle(), level.nativeValue)
    }

    /**
     * Resumes preview on the given [Surface], rebuilding renderer/pipelines if needed and
     * refreshing the bookmarked frame. Set [resumePlayback] to `false` to paint the frame without
     * automatically resuming audio output on foreground return.
     */
    @Throws(YACutException::class)
    fun resumePlayer(
        surface: Surface?,
        width: Int,
        height: Int,
        config: YACutPlayerConfig? = null,
        resumePlayback: Boolean = true,
    ) {
        val cfg = config ?: YACutPlayerConfig()
        YACutNative.nativeEditorResumePlayer(
            handle = requireHandle(),
            surface = surface,
            width = width,
            height = height,
            hasConfig = config != null,
            fpsNum = cfg.fpsNum,
            fpsDen = cfg.fpsDen,
            loop = cfg.loop,
            initialVolume = cfg.initialVolume,
            initialMuted = cfg.initialMuted,
            fillMode = cfg.fillMode.nativeValue,
            previewScale = cfg.previewScale,
            enableAudio = cfg.enableAudio,
            allowSilentAudioFallback = cfg.allowSilentAudioFallback,
            resumePlayback = resumePlayback,
        )
    }

    /**
     * Hot-swaps the rendering [Surface]. Passing `null` synchronously drains and detaches
     * the underlying `ANativeWindow` before returning (required inside `SurfaceHolder.Callback.surfaceDestroyed`).
     */
    @Throws(YACutException::class)
    fun replaceSurface(surface: Surface?, width: Int = 0, height: Int = 0) {
        YACutNative.nativeEditorReplaceSurface(requireHandle(), surface, width, height)
    }

    /** Updates the drawable pixel dimensions of the active Android preview surface. */
    fun resizeSurface(width: Int, height: Int) {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorResizeSurface(h, width, height)
        }
    }

    /** Updates the viewport fill mode on the active Android preview surface. */
    fun setSurfaceFillMode(fillMode: YACutFillMode) {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorSetSurfaceFillMode(h, fillMode.nativeValue)
        }
    }

    /** Marks the preview surface as backgrounded to block GPU submissions while offscreen. */
    fun setBackgrounded(backgrounded: Boolean) {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorSetBackgrounded(h, backgrounded)
        }
    }

    /** Trims transient GPU/texture and effect caches without detaching the active target. */
    fun trimMemory() {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorTrimMemory(h)
        }
    }

    /** Registers or clears a runtime lifecycle/fault listener (dispatched on the Main Looper). */
    fun setRuntimeEventListener(listener: ((YACutRuntimeEvent) -> Unit)?) {
        val h = handle.get()
        if (h == 0L) return
        if (listener == null) {
            YACutNative.nativeEditorSetRuntimeEventCallback(h, null)
            return
        }
        val bridge = YACutNative.RuntimeEventBridge { kind, errorCode, message ->
            val event = YACutRuntimeEvent(
                kind = YACutRuntimeEventKind.fromNative(kind),
                errorCode = YACutErrorCode.fromCode(errorCode),
                message = message,
            )
            mainHandler.post { listener(event) }
        }
        YACutNative.nativeEditorSetRuntimeEventCallback(h, bridge)
    }

    /** Enables or disables 1-second rolling per-node performance metric collection. */
    fun setPerfMetricsEnabled(enabled: Boolean) {
        val h = handle.get()
        if (h != 0L) {
            YACutNative.nativeEditorSetPerfMetricsEnabled(h, enabled)
        }
    }

    /** Polls the latest 1-second rolling per-node performance metrics snapshot. */
    fun pollPerfMetrics(): List<YACutPerfMetric> {
        val h = handle.get()
        return if (h != 0L) YACutNative.nativeEditorPollPerfMetrics(h).toList() else emptyList()
    }

    /** Idempotently releases native resources and invalidates this editor instance. */
    override fun close() {
        val h = handle.getAndSet(0L)
        if (h != 0L) {
            YACutNative.nativeEditorClose(h)
        }
    }

    internal fun requireHandle(): Long {
        val h = handle.get()
        if (h == 0L) {
            throw YACutException(YACutErrorCode.NOT_READY, "YACutEditor has been closed")
        }
        return h
    }

    companion object {
        /** Creates a new [YACutEditor] instance with Android native backends registered. */
        @JvmStatic
        @Throws(YACutException::class)
        fun create(config: YACutEditorConfig = YACutEditorConfig()): YACutEditor {
            val h = YACutNative.nativeEditorCreate(
                resourceRoot = config.resourceRoot,
                fpsNum = config.fpsNum,
                fpsDen = config.fpsDen,
                preferGpu = config.preferGpu,
                workingPrecision = config.workingPrecision.nativeValue,
                workingColorSpace = config.workingColorSpace.nativeValue,
                decodeSessionSoftLimit = config.decodeSessionSoftLimit,
                enableMetrics = config.enableMetrics,
            )
            return YACutEditor(h)
        }
    }
}
