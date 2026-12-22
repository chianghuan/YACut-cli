// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import android.content.ComponentCallbacks2
import android.content.Context
import android.os.Handler
import android.os.Looper
import android.view.Surface
import com.yacut.sdk.YACutEditor
import com.yacut.sdk.YACutEditorConfig
import com.yacut.sdk.YACutEditorTarget
import com.yacut.sdk.YACutExportCheckpoint
import com.yacut.sdk.YACutExportConfig
import com.yacut.sdk.YACutExportState
import com.yacut.sdk.YACutExporter
import com.yacut.sdk.YACutFillMode
import com.yacut.sdk.YACutMediaKind
import com.yacut.sdk.YACutMediaProbe
import com.yacut.sdk.YACutPlayerConfig
import com.yacut.sdk.YACutPlayerState
import com.yacut.sdk.YACutRuntimeEvent
import com.yacut.sdk.YACutRuntimeEventKind
import com.yacut.sdk.YACutScrubAccuracy
import com.yacut.sdk.YACutSuspendLevel
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

data class LoadDraftResult(
    val errorMessage: String? = null,
    val warnings: List<String> = emptyList(),
)

data class PendingCheckpointSummary(
    val presetId: String,
    val progress: Double,
    val outputPath: String,
)

private data class PersistedExportCheckpoint(
    val draftPath: String,
    val draftJson: String?,
    val presetId: String,
    val outputPath: String,
    val checkpointJson: String,
    val progress: Double,
)

/**
 * App 层预览引擎编排器（对应 iOS `PreviewEngine.swift`）：
 * 仅依赖 `com.yacut.sdk.*` 公共 Kotlin API（`YACutEditor` / `YACutPlayer` / `YACutExporter` /
 * `YACutMediaProbe` / `YACutExportCheckpoint` / `YACutPerfMetric`），负责：
 * - 草稿加载与基于 `YACutMediaProbe` 的媒体自动封包；
 * - 严格的 Android `SurfaceHolder.Callback` 同步解绑与热重建；
 * - Activity / `ProcessLifecycleOwner` 前后台挂起、低内存裁剪与后台导出断点持久化/自动续导；
 * - `YACutRuntimeEvent` 故障自愈。
 */
class PreviewEngine(context: Context) {
    private val appContext = context.applicationContext
    private val lock = ReentrantLock()
    private val mainHandler = Handler(Looper.getMainLooper())
    private val exportExecutor = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "yacut-preview-export").apply { isDaemon = true }
    }
    private val checkpointExecutor = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "yacut-preview-checkpoint").apply { isDaemon = true }
    }

    private var surface: Surface? = null
    private var surfaceWidth: Int = 1
    private var surfaceHeight: Int = 1

    private var editor: YACutEditor? = null
    private var currentDraftPath: String = ""
    private var currentDraftJson: String = ""
    private var backgrounded: Boolean = false
    private var suspended: Boolean = false
    private var loopEnabled: Boolean = true
    private var muted: Boolean = false
    private var volume: Float = 1.0f
    private var runtimeNotice: String? = null

    // Scrub 业务状态（App 层策略：拖动前若在播放则松手自动恢复）
    private var isScrubbing: Boolean = false
    private var scrubWasPlaying: Boolean = false
    private var scrubPreviewMs: Double = 0.0
    private var lastSeekUs: Long = -1L

    // 后台导出会话（基于 editor.cloneEditor() 独立导出，不阻塞前台预览）
    private var exportEditor: YACutEditor? = null
    private var isExportingFlag: Boolean = false
    private var isCheckpointingFlag: Boolean = false
    private var activeExportPresetId: String = ""
    private var activeExportOutputPath: String = ""
    private var activeExportDraftPath: String = ""
    private var activeExportDraftJson: String = ""
    private var activeExportProgress: Double = 0.0

    var onRuntimeStatusChanged: ((String?) -> Unit)? = null
    var onExportCheckpointPaused: ((Double, String) -> Unit)? = null

    fun hasValidSurface(): Boolean = lock.withLock {
        val s = surface
        s != null && s.isValid
    }

    /**
     * `SurfaceHolder.Callback.surfaceCreated` 入口：
     * - 若已有 Editor（如后台返回或 Surface 重建），按需执行 `resumePlayer(..., resumePlayback = false)`
     *   或 `replaceSurface(...)`，立刻刷新首帧而不突兀自动外放声音；
     * - 首次创建则记录 Surface，由 ViewModel 触发默认示例草稿加载。
     */
    fun onSurfaceCreated(newSurface: Surface, width: Int, height: Int) {
        val w = max(1, width)
        val h = max(1, height)
        val ed: YACutEditor?
        val wasSuspended: Boolean
        val isBg: Boolean
        val wantLoop: Boolean
        val wantMute: Boolean
        val wantVol: Float

        lock.withLock {
            surface = newSurface
            surfaceWidth = w
            surfaceHeight = h
            ed = editor
            wasSuspended = suspended
            isBg = backgrounded
            wantLoop = loopEnabled
            wantMute = muted
            wantVol = volume
        }

        if (ed != null && !ed.isClosed && !isBg && newSurface.isValid) {
            if (wasSuspended || ed.currentTarget != YACutEditorTarget.PLAYER) {
                val playerCfg = buildPlayerConfig(wantLoop, wantMute, wantVol)
                val resumed = runCatching {
                    ed.resumePlayer(
                        surface = newSurface,
                        width = w,
                        height = h,
                        config = playerCfg,
                        resumePlayback = false,
                    )
                }.isSuccess
                if (resumed) {
                    runCatching { ed.player.setLooping(wantLoop) }
                    runCatching { ed.player.setMuted(wantMute) }
                    runCatching { ed.player.setVolume(wantVol) }
                    lock.withLock { suspended = false }
                }
            } else {
                runCatching { ed.replaceSurface(newSurface, w, h) }
            }
        }
    }

    /**
     * `SurfaceHolder.Callback.surfaceChanged` 入口：通知引擎更新 Swapchain / 视口尺寸。
     */
    fun onSurfaceChanged(changedSurface: Surface, width: Int, height: Int) {
        val w = max(1, width)
        val h = max(1, height)
        val ed: YACutEditor?
        val surfaceReplaced: Boolean
        val isBg: Boolean

        lock.withLock {
            surfaceReplaced = (surface !== changedSurface)
            surface = changedSurface
            surfaceWidth = w
            surfaceHeight = h
            ed = editor
            isBg = backgrounded
        }

        if (ed != null && !ed.isClosed && !isBg && changedSurface.isValid) {
            if (surfaceReplaced && ed.currentTarget == YACutEditorTarget.PLAYER) {
                runCatching { ed.replaceSurface(changedSurface, w, h) }
            } else {
                runCatching { ed.resizeSurface(w, h) }
            }
        }
    }

    /**
     * `SurfaceHolder.Callback.surfaceDestroyed` 入口：
     * **必须同步执行** `replaceSurface(null, 0, 0)` 后才允许返回，确保 `ANativeWindow` 绝不在销毁后被访问。
     */
    fun onSurfaceDestroyedSync() {
        val ed: YACutEditor?
        lock.withLock {
            surface = null
            ed = editor
        }
        if (ed != null && !ed.isClosed) {
            runCatching { ed.replaceSurface(null, 0, 0) }
        }
    }

    /**
     * 加载草稿 JSON 或本地音视频/图片文件（自动使用 `YACutMediaProbe.probe()` 探测并封装为 v2 草稿）。
     */
    fun loadFile(path: String, autoPlay: Boolean): LoadDraftResult {
        if (path.isBlank()) {
            return LoadDraftResult(errorMessage = "文件路径为空")
        }

        cancelActiveExportOnly()
        val existingPersisted = loadPersistedCheckpoint()
        if (existingPersisted != null &&
            existingPersisted.draftPath.isNotEmpty() &&
            existingPersisted.draftPath != path
        ) {
            clearPersistedCheckpoint(discardFiles = true)
        }

        val file = File(path)
        val resourceRoot = file.parentFile?.absolutePath ?: "."
        val draftJson = try {
            prepareDraftJson(file)
        } catch (e: Exception) {
            return LoadDraftResult(errorMessage = "无法解析草稿或媒体文件：${e.localizedMessage ?: e.message}")
        }

        // 若磁盘草稿内容已变化，主动清理过期断点，避免误向用户展示失效续导入口。
        loadPersistedCheckpoint()?.let { persisted ->
            val pathMismatch = persisted.draftPath.isEmpty() || persisted.draftPath != path
            val jsonMismatch = persisted.draftJson != null && persisted.draftJson != draftJson
            if (pathMismatch || jsonMismatch) {
                clearPersistedCheckpoint(discardFiles = true)
            }
        }

        val targetSurface: Surface?
        val drawW: Int
        val drawH: Int
        val isBg: Boolean
        val wantLoop: Boolean
        val wantMute: Boolean
        val wantVol: Float
        val oldEditor: YACutEditor?

        lock.withLock {
            targetSurface = surface
            drawW = surfaceWidth
            drawH = surfaceHeight
            isBg = backgrounded
            wantLoop = loopEnabled
            wantMute = muted
            wantVol = volume
            oldEditor = editor
            editor = null
            currentDraftPath = ""
            currentDraftJson = ""
            suspended = false
            isScrubbing = false
            scrubWasPlaying = false
            lastSeekUs = -1L
            runtimeNotice = null
        }

        if (oldEditor != null && !oldEditor.isClosed) {
            runCatching { oldEditor.setRuntimeEventListener(null) }
            runCatching { oldEditor.releaseResources() }
            runCatching { oldEditor.close() }
        }

        if (targetSurface == null || !targetSurface.isValid) {
            return LoadDraftResult(errorMessage = "渲染画布尚未就绪")
        }

        val editorCfg = YACutEditorConfig(
            resourceRoot = resourceRoot.ifEmpty { "." },
            fpsNum = 30,
            fpsDen = 1,
            preferGpu = true,
            enableMetrics = true,
        )

        val newEditor = try {
            YACutEditor.create(editorCfg)
        } catch (e: Exception) {
            return LoadDraftResult(errorMessage = "创建 YACutEditor 失败：${e.localizedMessage ?: e.message}")
        }

        val warnings = try {
            newEditor.load(draftJson)
        } catch (e: Exception) {
            runCatching { newEditor.close() }
            return LoadDraftResult(errorMessage = "草稿加载失败：${e.localizedMessage ?: e.message}")
        }

        if (newEditor.durationMs <= 0.0) {
            runCatching { newEditor.close() }
            return LoadDraftResult(errorMessage = "草稿没有可播放的内容", warnings = warnings)
        }

        runCatching { newEditor.setPerfMetricsEnabled(true) }
        runCatching { newEditor.setBackgrounded(isBg) }
        newEditor.setRuntimeEventListener { event ->
            handleRuntimeEvent(event)
        }

        val playerCfg = buildPlayerConfig(wantLoop, wantMute, wantVol)
        try {
            newEditor.attachPlayer(
                surface = targetSurface,
                width = drawW,
                height = drawH,
                config = playerCfg,
            )
        } catch (e: Exception) {
            runCatching { newEditor.close() }
            return LoadDraftResult(
                errorMessage = "绑定渲染画布或打开解码器失败：${e.localizedMessage ?: e.message}",
                warnings = warnings,
            )
        }

        val player = newEditor.player
        runCatching { player.setLooping(wantLoop) }
        runCatching { player.setMuted(wantMute) }
        runCatching { player.setVolume(wantVol) }

        // 同步预呈首帧，消除起播黑屏。
        runCatching { player.seek(0.0) }

        if (autoPlay && !isBg) {
            try {
                player.play()
            } catch (e: Exception) {
                runCatching { newEditor.releaseResources() }
                runCatching { newEditor.close() }
                return LoadDraftResult(
                    errorMessage = "启动播放失败：${e.localizedMessage ?: e.message}",
                    warnings = warnings,
                )
            }
        }

        lock.withLock {
            editor = newEditor
            currentDraftPath = path
            currentDraftJson = draftJson
            suspended = false
        }

        return LoadDraftResult(errorMessage = null, warnings = warnings)
    }

    fun togglePlayPause() {
        val ed: YACutEditor?
        val isBg: Boolean
        lock.withLock {
            ed = editor
            isBg = backgrounded
        }
        val player = ed?.takeIf { !it.isClosed }?.player ?: return
        if (player.snapshot.state == YACutPlayerState.PLAYING) {
            runCatching { player.pause() }
        } else if (!isBg) {
            runCatching { player.play() }
        }
    }

    fun stopAndRewind() {
        val ed = lock.withLock { editor }?.takeIf { !it.isClosed } ?: return
        runCatching { ed.player.stop() }
        runCatching { ed.player.seek(0.0) }
    }

    fun stepByMs(deltaMs: Double) {
        val ed = lock.withLock { editor }?.takeIf { !it.isClosed } ?: return
        val player = ed.player
        val target = min(max(0.0, player.snapshot.playheadMs + deltaMs), ed.durationMs)
        runCatching { player.seek(target) }
    }

    fun beginScrub(fraction: Double) {
        val clamped = fraction.coerceIn(0.0, 1.0)
        val ed: YACutEditor?
        val targetMs: Double
        lock.withLock {
            ed = editor?.takeIf { !it.isClosed }
            targetMs = (ed?.durationMs ?: 0.0) * clamped
            if (!isScrubbing) {
                isScrubbing = true
                scrubWasPlaying = (ed?.player?.snapshot?.state == YACutPlayerState.PLAYING)
            }
            scrubPreviewMs = targetMs
        }
        val player = ed?.player ?: return
        runCatching { player.beginScrub() }
        runCatching { player.scrub(targetMs, YACutScrubAccuracy.AUTO_VELOCITY) }
    }

    fun scrubToFraction(fraction: Double) {
        val clamped = fraction.coerceIn(0.0, 1.0)
        val ed: YACutEditor?
        val targetMs: Double
        lock.withLock {
            ed = editor?.takeIf { !it.isClosed }
            targetMs = (ed?.durationMs ?: 0.0) * clamped
            scrubPreviewMs = targetMs
        }
        runCatching { ed?.player?.scrub(targetMs, YACutScrubAccuracy.AUTO_VELOCITY) }
    }

    fun endScrub(fraction: Double) {
        val clamped = fraction.coerceIn(0.0, 1.0)
        val ed: YACutEditor?
        val targetMs: Double
        val resume: Boolean
        lock.withLock {
            ed = editor?.takeIf { !it.isClosed }
            targetMs = (ed?.durationMs ?: 0.0) * clamped
            isScrubbing = false
            scrubPreviewMs = targetMs
            resume = scrubWasPlaying
            scrubWasPlaying = false
        }
        val player = ed?.player ?: return
        val startNs = System.nanoTime()
        runCatching { player.endScrub(targetMs, hasFinalPosition = true) }
        val elapsedUs = (System.nanoTime() - startNs) / 1_000L
        lock.withLock { lastSeekUs = elapsedUs }
        if (resume) {
            runCatching { player.play() }
        }
    }

    fun setLoopEnabled(enabled: Boolean) {
        val ed = lock.withLock {
            loopEnabled = enabled
            editor?.takeIf { !it.isClosed }
        }
        runCatching { ed?.player?.setLooping(enabled) }
    }

    fun setMuted(muted: Boolean) {
        val ed = lock.withLock {
            this.muted = muted
            editor?.takeIf { !it.isClosed }
        }
        runCatching { ed?.player?.setMuted(muted) }
    }

    fun setVolume(volume: Float) {
        val clamped = volume.coerceIn(0.0f, 2.0f)
        val ed = lock.withLock {
            this.volume = clamped
            editor?.takeIf { !it.isClosed }
        }
        runCatching { ed?.player?.setVolume(clamped) }
    }

    /**
     * `onStop` / App 进入后台生命周期入口：
     * - 若正在导出：调用 `pauseAndCheckpoint()` 持久化断点至 `cacheDir/yacut_resume/pending_export_checkpoint.json`
     *   并对导出与预览 Editor 执行 `suspend(DEEP)`；
     * - 若仅在预览：执行 `suspend(LIGHT)` 停泵/解绑 Surface 但保留热解码管线以便回前台瞬时恢复。
     */
    fun handleOnStop() {
        val ed: YACutEditor?
        val exporting: Boolean
        lock.withLock {
            if (backgrounded) return
            backgrounded = true
            ed = editor?.takeIf { !it.isClosed }
            exporting = isExportingFlag
        }

        runCatching { ed?.setBackgrounded(true) }

        if (exporting) {
            checkpointExecutor.execute { pauseExportAndSuspendDeep() }
        } else if (ed != null) {
            runCatching { ed.suspend(YACutSuspendLevel.LIGHT) }
            lock.withLock { suspended = true }
        }
    }

    /**
     * `onTrimMemory(level)` 内存压力治理入口：
     * - `TRIM_MEMORY_RUNNING_*`（前台内存紧张）：非阻塞调用 `trimMemory()` 释放瞬态 GPU/纹理池，不打断播放；
     * - `TRIM_MEMORY_UI_HIDDEN` / `TRIM_MEMORY_BACKGROUND` 及更高级别：若在导出则落盘断点，并对所有 Editor 执行 `suspend(DEEP)`。
     */
    fun handleTrimMemory(level: Int) {
        val ed: YACutEditor?
        val expEd: YACutEditor?
        val exporting: Boolean
        lock.withLock {
            ed = editor?.takeIf { !it.isClosed }
            expEd = exportEditor?.takeIf { !it.isClosed }
            exporting = isExportingFlag
        }

        val isBackgroundTrim = level >= ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN
        if (isBackgroundTrim) {
            if (exporting) {
                checkpointExecutor.execute { pauseExportAndSuspendDeep() }
            } else if (ed != null) {
                runCatching { ed.suspend(YACutSuspendLevel.DEEP) }
                lock.withLock { suspended = true }
            }
        } else {
            runCatching { ed?.trimMemory() }
            runCatching { expEd?.trimMemory() }
        }
    }

    /**
     * `onStart` / App 返回前台生命周期入口：
     * - 恢复画布并刷新挂起前书签首帧（`resumePlayback = false`，避免突兀自动出声）；
     * - 返回是否存在可自动续导的持久化断点（由 ViewModel 自动触发 `resumePendingExport`）。
     */
    fun handleOnStart(): Boolean {
        val wasBg: Boolean
        val wasSuspended: Boolean
        val ed: YACutEditor?
        val curSurface: Surface?
        val drawW: Int
        val drawH: Int
        val wantLoop: Boolean
        val wantMute: Boolean
        val wantVol: Float

        lock.withLock {
            wasBg = backgrounded
            backgrounded = false
            wasSuspended = suspended
            ed = editor?.takeIf { !it.isClosed }
            curSurface = surface
            drawW = surfaceWidth
            drawH = surfaceHeight
            wantLoop = loopEnabled
            wantMute = muted
            wantVol = volume
        }

        if (!wasBg && !wasSuspended) {
            return hasPendingExportCheckpoint()
        }

        runCatching { ed?.setBackgrounded(false) }

        if (ed != null && curSurface != null && curSurface.isValid &&
            (wasSuspended || ed.currentTarget != YACutEditorTarget.PLAYER)
        ) {
            val playerCfg = buildPlayerConfig(wantLoop, wantMute, wantVol)
            val resumed = runCatching {
                ed.resumePlayer(
                    surface = curSurface,
                    width = drawW,
                    height = drawH,
                    config = playerCfg,
                    resumePlayback = false,
                )
            }.isSuccess
            if (resumed) {
                runCatching { ed.player.setLooping(wantLoop) }
                runCatching { ed.player.setMuted(wantMute) }
                runCatching { ed.player.setVolume(wantVol) }
                lock.withLock { suspended = false }
            }
        }

        return hasPendingExportCheckpoint()
    }

    /**
     * 用户主动在导出面板触发暂停并保存断点（便于测试或临时释放资源）。
     */
    fun pauseActiveExportToCheckpoint() {
        checkpointExecutor.execute {
            val expEd: YACutEditor?
            val exporting: Boolean
            val draftPath: String
            val draftJson: String
            val presetId: String
            val outputPath: String
            val progress: Double

            lock.withLock {
                if (isCheckpointingFlag || !isExportingFlag || exportEditor == null) return@execute
                isCheckpointingFlag = true
                expEd = exportEditor
                exporting = isExportingFlag
                draftPath = activeExportDraftPath
                draftJson = activeExportDraftJson
                presetId = activeExportPresetId
                outputPath = activeExportOutputPath
                progress = activeExportProgress
            }

            if (exporting && expEd != null && !expEd.isClosed) {
                runCatching {
                    val cp = expEd.exporter.pauseAndCheckpoint()
                    val snap = expEd.exporter.snapshot
                    val latestProgress = max(progress, snap.progress.coerceIn(0.0, 1.0))
                    savePersistedCheckpoint(
                        PersistedExportCheckpoint(
                            draftPath = draftPath,
                            draftJson = draftJson.ifEmpty { null },
                            presetId = presetId,
                            outputPath = outputPath,
                            checkpointJson = cp.toJson(),
                            progress = latestProgress,
                        ),
                    )
                    mainHandler.post {
                        onExportCheckpointPaused?.invoke(latestProgress, presetId)
                    }
                }
                runCatching { expEd.suspend(YACutSuspendLevel.DEEP) }
            }
            lock.withLock { isCheckpointingFlag = false }
        }
    }

    private fun pauseExportAndSuspendDeep() {
        val expEd: YACutEditor?
        val previewEd: YACutEditor?
        val exporting: Boolean
        val draftPath: String
        val draftJson: String
        val presetId: String
        val outputPath: String
        val progress: Double

        lock.withLock {
            if (isCheckpointingFlag) return
            expEd = exportEditor?.takeIf { !it.isClosed }
            previewEd = editor?.takeIf { !it.isClosed }
            exporting = isExportingFlag
            draftPath = activeExportDraftPath
            draftJson = activeExportDraftJson
            presetId = activeExportPresetId
            outputPath = activeExportOutputPath
            progress = activeExportProgress
            if (exporting && expEd != null) {
                isCheckpointingFlag = true
            }
        }

        if (exporting && expEd != null) {
            runCatching {
                val cp = expEd.exporter.pauseAndCheckpoint()
                val snap = expEd.exporter.snapshot
                val latestProgress = max(progress, snap.progress.coerceIn(0.0, 1.0))
                savePersistedCheckpoint(
                    PersistedExportCheckpoint(
                        draftPath = draftPath,
                        draftJson = draftJson.ifEmpty { null },
                        presetId = presetId,
                        outputPath = outputPath,
                        checkpointJson = cp.toJson(),
                        progress = latestProgress,
                    ),
                )
                mainHandler.post {
                    onExportCheckpointPaused?.invoke(latestProgress, presetId)
                }
            }
            runCatching { expEd.suspend(YACutSuspendLevel.DEEP) }
            lock.withLock { isCheckpointingFlag = false }
        }

        if (previewEd != null) {
            runCatching { previewEd.suspend(YACutSuspendLevel.DEEP) }
            lock.withLock { suspended = true }
        }
    }

    private fun handleRuntimeEvent(event: YACutRuntimeEvent) {
        var notice: String? = lock.withLock { runtimeNotice }
        when (event.kind) {
            YACutRuntimeEventKind.SURFACE_LOST -> {
                val isBg: Boolean
                val ed: YACutEditor?
                val curSurface: Surface?
                val drawW: Int
                val drawH: Int
                lock.withLock {
                    isBg = backgrounded
                    ed = editor?.takeIf { !it.isClosed }
                    curSurface = surface
                    drawW = surfaceWidth
                    drawH = surfaceHeight
                }
                if (!isBg && ed != null && curSurface != null && curSurface.isValid) {
                    runCatching { ed.replaceSurface(curSurface, drawW, drawH) }
                }
            }

            YACutRuntimeEventKind.DEVICE_LOST -> {
                val isBg: Boolean
                val ed: YACutEditor?
                val curSurface: Surface?
                val drawW: Int
                val drawH: Int
                lock.withLock {
                    isBg = backgrounded
                    ed = editor?.takeIf { !it.isClosed }
                    curSurface = surface
                    drawW = surfaceWidth
                    drawH = surfaceHeight
                }
                if (!isBg && ed != null && curSurface != null && curSurface.isValid) {
                    runCatching {
                        ed.resumePlayer(
                            surface = curSurface,
                            width = drawW,
                            height = drawH,
                            config = null,
                            resumePlayback = false,
                        )
                    }
                }
            }

            YACutRuntimeEventKind.AUDIO_FALLBACK_SILENT -> {
                notice = "音频设备不可用，已切换静音兜底"
                lock.withLock { runtimeNotice = notice }
            }

            YACutRuntimeEventKind.AUDIO_RECOVERED -> {
                notice = null
                lock.withLock { runtimeNotice = null }
            }

            YACutRuntimeEventKind.EXPORT_SUSPENDED -> {
                // 交由导出状态回调刷新 UI
            }
        }
        mainHandler.post {
            onRuntimeStatusChanged?.invoke(notice)
        }
    }

    fun snapshot(): PreviewSnapshot {
        val ed: YACutEditor?
        val isLoop: Boolean
        val isMuted: Boolean
        val vol: Float
        val scrubbing: Boolean
        val previewMs: Double
        val seekUs: Long
        lock.withLock {
            ed = editor?.takeIf { !it.isClosed }
            isLoop = loopEnabled
            isMuted = muted
            vol = volume
            scrubbing = isScrubbing
            previewMs = scrubPreviewMs
            seekUs = lastSeekUs
        }

        if (ed == null) {
            return PreviewSnapshot(
                isLooping = isLoop,
                isMuted = isMuted,
                volume = vol,
                lastSeekUs = seekUs,
            )
        }

        val snap = runCatching { ed.player.snapshot }.getOrNull()
        val dur = runCatching { ed.durationMs }.getOrDefault(0.0)
        val pos = if (scrubbing) previewMs else (snap?.playheadMs ?: 0.0)
        val progress = if (dur > 0.0) (pos / dur).coerceIn(0.0, 1.0) else 0.0
        val usingVulkan = runCatching { ed.usingVulkanSurface }.getOrDefault(false)
        val usingGpu = runCatching { ed.usingGpuRenderer }.getOrDefault(false)
        val silentFallback = runCatching { ed.player.isSilentAudioFallback }.getOrDefault(false)
        val audioTag = if (silentFallback) "静音兜底" else "AAudio"
        val backendSummary = when {
            usingVulkan -> "Vulkan GPU · $audioTag"
            usingGpu -> "GPU 离屏 · $audioTag"
            else -> "CPU 软渲染 · $audioTag"
        }

        val metrics = runCatching { ed.pollPerfMetrics() }.getOrDefault(emptyList())
        return PreviewSnapshot(
            playheadMs = pos,
            durationMs = dur,
            progress = progress,
            isPlaying = (snap?.state == YACutPlayerState.PLAYING),
            isLooping = isLoop,
            isMuted = isMuted,
            volume = vol,
            canvasWidth = runCatching { ed.canvasWidth }.getOrDefault(0),
            canvasHeight = runCatching { ed.canvasHeight }.getOrDefault(0),
            fps = runCatching { ed.fpsNum }.getOrDefault(30).let { if (it > 0) it else 30 },
            presentedFrames = runCatching { ed.presentedFrames }.getOrDefault(0L),
            lastSeekUs = seekUs,
            usingGpu = usingVulkan || usingGpu,
            audioFallbackSilent = silentFallback,
            backendSummary = backendSummary,
            formattedTimecode = formatTimecode(pos),
            metrics = metrics,
        )
    }

    fun currentDraftJson(): String {
        val raw = lock.withLock { currentDraftJson }
        if (raw.isEmpty()) return ""
        return runCatching { JSONObject(raw).toString(2) }.getOrDefault(raw)
    }

    fun currentPlanDump(): String {
        val ed = lock.withLock { editor?.takeIf { !it.isClosed } } ?: return ""
        return runCatching { ed.dumpPlan() }.getOrDefault("")
    }

    /**
     * 使用 `YACutEditor.cloneEditor()` + `YACutExporter` 在后台线程导出，不阻塞前台预览。
     */
    fun startExport(
        outputPath: String,
        presetName: String,
        onProgress: (Double) -> Unit,
        onComplete: (ExportRunOutcome) -> Unit,
    ): Boolean {
        clearPersistedCheckpoint(discardFiles = true)

        val ed: YACutEditor
        lock.withLock {
            val current = editor?.takeIf { !it.isClosed }
            if (isExportingFlag || current == null) return false
            ed = current
            isExportingFlag = true
            activeExportPresetId = presetName
            activeExportOutputPath = outputPath
            activeExportDraftPath = currentDraftPath
            activeExportDraftJson = currentDraftJson
            activeExportProgress = 0.0
        }

        val cloned = try {
            ed.cloneEditor()
        } catch (_: Exception) {
            lock.withLock { isExportingFlag = false }
            return false
        }

        val cfg = YACutExportConfig.withPreset(presetName, outputPath).copy(
            fpsNum = ed.fpsNum,
            fpsDen = ed.fpsDen,
        )

        lock.withLock { exportEditor = cloned }

        runExportWorker(
            cloned = cloned,
            config = cfg,
            checkpoint = null,
            presetName = presetName,
            outputPath = outputPath,
            onProgress = onProgress,
            onComplete = onComplete,
        )
        return true
    }

    fun hasPendingExportCheckpoint(): Boolean {
        val persisted = loadPersistedCheckpoint() ?: return false
        val currentPath: String
        val currentJson: String
        val exporting: Boolean
        val hasEditor: Boolean
        lock.withLock {
            currentPath = currentDraftPath
            currentJson = currentDraftJson
            exporting = isExportingFlag
            hasEditor = (editor != null && editor?.isClosed == false)
        }
        if (!hasEditor || exporting) return false

        if (persisted.draftPath.isNotEmpty() && currentPath.isNotEmpty() &&
            persisted.draftPath != currentPath
        ) {
            return false
        }
        if (persisted.draftJson != null && currentJson.isNotEmpty() &&
            persisted.draftJson != currentJson
        ) {
            clearPersistedCheckpoint(discardFiles = true)
            return false
        }
        val checkpoint = runCatching {
            YACutExportCheckpoint.fromJson(persisted.checkpointJson)
        }.getOrNull()
        if (checkpoint == null || !checkpoint.isValid) {
            clearPersistedCheckpoint(discardFiles = true)
            return false
        }
        return true
    }

    fun pendingExportCheckpointInfo(): PendingCheckpointSummary? {
        val persisted = loadPersistedCheckpoint() ?: return null
        return PendingCheckpointSummary(
            presetId = persisted.presetId,
            progress = persisted.progress,
            outputPath = persisted.outputPath,
        )
    }

    /**
     * 从持久化断点自动续导（无损拼接分段并清理暂存目录）。
     */
    fun resumePendingExport(
        onProgress: (Double) -> Unit,
        onComplete: (ExportRunOutcome) -> Unit,
    ): Boolean {
        val persisted = loadPersistedCheckpoint() ?: return false
        val checkpoint = runCatching {
            YACutExportCheckpoint.fromJson(persisted.checkpointJson)
        }.getOrNull()
        if (checkpoint == null || !checkpoint.isValid) {
            clearPersistedCheckpoint(discardFiles = true)
            return false
        }

        val ed: YACutEditor
        lock.withLock {
            val current = editor?.takeIf { !it.isClosed }
            if (isExportingFlag || current == null) return false
            val pathMismatch = persisted.draftPath.isNotEmpty() &&
                currentDraftPath.isNotEmpty() &&
                persisted.draftPath != currentDraftPath
            val jsonMismatch = persisted.draftJson != null &&
                currentDraftJson.isNotEmpty() &&
                persisted.draftJson != currentDraftJson
            if (pathMismatch || jsonMismatch) {
                YACutExporter.discardCheckpoint(checkpoint)
                clearPersistedCheckpoint(discardFiles = true)
                return false
            }
            ed = current
            isExportingFlag = true
            activeExportPresetId = persisted.presetId
            activeExportOutputPath = persisted.outputPath
            activeExportDraftPath = persisted.draftPath
            activeExportDraftJson = currentDraftJson
            activeExportProgress = persisted.progress
        }

        val cloned = try {
            ed.cloneEditor()
        } catch (_: Exception) {
            lock.withLock { isExportingFlag = false }
            return false
        }

        val cfg = YACutExportConfig.withPreset(persisted.presetId, persisted.outputPath).copy(
            fpsNum = ed.fpsNum,
            fpsDen = ed.fpsDen,
        )

        lock.withLock { exportEditor = cloned }

        runExportWorker(
            cloned = cloned,
            config = cfg,
            checkpoint = checkpoint,
            presetName = persisted.presetId,
            outputPath = persisted.outputPath,
            onProgress = onProgress,
            onComplete = onComplete,
        )
        return true
    }

    private fun runExportWorker(
        cloned: YACutEditor,
        config: YACutExportConfig,
        checkpoint: YACutExportCheckpoint?,
        presetName: String,
        outputPath: String,
        onProgress: (Double) -> Unit,
        onComplete: (ExportRunOutcome) -> Unit,
    ) {
        exportExecutor.execute {
            val outputFile = File(outputPath)
            try {
                cloned.attachExporter(config)
                val progressBridge: (com.yacut.sdk.YACutExportSnapshot) -> Unit = { snap ->
                    val clamped = snap.progress.coerceIn(0.0, 1.0)
                    lock.withLock { activeExportProgress = clamped }
                    onProgress(clamped)
                }

                if (checkpoint != null) {
                    try {
                        cloned.exporter.startFromCheckpoint(checkpoint, progressBridge)
                    } catch (e: Exception) {
                        // 指纹不匹配或断点文件失效时自动清理磁盘残留，防止死锁。
                        runCatching { YACutExporter.discardCheckpoint(checkpoint) }
                        clearPersistedCheckpoint(discardFiles = true)
                        throw e
                    }
                } else {
                    cloned.exporter.start(progressBridge)
                }

                cloned.exporter.waitForCompletion()

                val finalSnap = cloned.exporter.snapshot
                if (finalSnap.state == YACutExportState.PAUSED) {
                    runCatching { cloned.suspend(YACutSuspendLevel.DEEP) }
                    runCatching { cloned.close() }
                    lock.withLock {
                        exportEditor = null
                        isExportingFlag = false
                    }
                    val pausedProgress = finalSnap.progress.coerceIn(0.0, 1.0)
                    mainHandler.post {
                        onComplete(ExportRunOutcome.PausedAtCheckpoint(pausedProgress, presetName, outputFile))
                    }
                    return@execute
                }

                runCatching { cloned.detachTarget() }
                runCatching { cloned.close() }
                removePersistedCheckpointFile()

                lock.withLock {
                    exportEditor = null
                    isExportingFlag = false
                }
                mainHandler.post {
                    onComplete(ExportRunOutcome.Completed(outputFile, presetName))
                }
            } catch (e: Exception) {
                val finalSnap = runCatching { cloned.exporter.snapshot }.getOrNull()
                if (finalSnap?.state == YACutExportState.PAUSED) {
                    runCatching { cloned.suspend(YACutSuspendLevel.DEEP) }
                    runCatching { cloned.close() }
                    lock.withLock {
                        exportEditor = null
                        isExportingFlag = false
                    }
                    val pausedProgress = finalSnap.progress.coerceIn(0.0, 1.0)
                    mainHandler.post {
                        onComplete(ExportRunOutcome.PausedAtCheckpoint(pausedProgress, presetName, outputFile))
                    }
                    return@execute
                }

                runCatching { cloned.detachTarget() }
                runCatching { cloned.close() }
                if (checkpoint != null) {
                    runCatching { YACutExporter.discardCheckpoint(checkpoint) }
                }
                clearPersistedCheckpoint(discardFiles = true)

                lock.withLock {
                    exportEditor = null
                    isExportingFlag = false
                }

                val outcome = if (finalSnap?.state == YACutExportState.CANCELLED) {
                    ExportRunOutcome.Cancelled
                } else {
                    ExportRunOutcome.Failed("导出失败：${e.localizedMessage ?: e.message ?: "未知错误"}")
                }
                mainHandler.post { onComplete(outcome) }
            }
        }
    }

    private fun cancelActiveExportOnly() {
        val expEd = lock.withLock { exportEditor?.takeIf { !it.isClosed } }
        runCatching { expEd?.exporter?.cancel() }
    }

    fun cancelExport() {
        cancelActiveExportOnly()
        clearPersistedCheckpoint(discardFiles = true)
    }

    fun shutdown() {
        cancelActiveExportOnly()
        val ed: YACutEditor?
        lock.withLock {
            ed = editor
            editor = null
            exportEditor = null
            isExportingFlag = false
            suspended = false
            surface = null
        }
        if (ed != null && !ed.isClosed) {
            runCatching { ed.setRuntimeEventListener(null) }
            runCatching { ed.releaseResources() }
            runCatching { ed.close() }
        }
        exportExecutor.shutdownNow()
        checkpointExecutor.shutdownNow()
    }

    // ---- Draft Preparation (通过 YACutMediaProbe 探测媒体并动态封装 v2 草稿) ----

    private fun prepareDraftJson(file: File): String {
        if (file.extension.equals("json", ignoreCase = true)) {
            return file.readText(Charsets.UTF_8)
        }

        val probe = YACutMediaProbe.probe(file.absolutePath)
        val filename = file.name

        return when (probe.kind) {
            YACutMediaKind.IMAGE -> {
                val (w, h) = clampedEvenCanvas(probe.width, probe.height, maxSide = 1920)
                buildSingleClipDraftJson(
                    width = w,
                    height = h,
                    assetId = "img",
                    assetPath = filename,
                    trackId = "t1",
                    trackKind = "video",
                    clipType = "image",
                    durationMs = 5000,
                    includeSourceIn = false,
                )
            }

            YACutMediaKind.AUDIO -> {
                val durMs = max(1, probe.durationMs.roundToInt())
                buildSingleClipDraftJson(
                    width = 1280,
                    height = 720,
                    assetId = "a",
                    assetPath = filename,
                    trackId = "a1",
                    trackKind = "audio",
                    clipType = "audio",
                    durationMs = durMs,
                    includeSourceIn = true,
                )
            }

            else -> {
                val w = if (probe.width > 0) probe.width else 1280
                val h = if (probe.height > 0) probe.height else 720
                val durMs = if (probe.durationMs > 0.0) max(1, probe.durationMs.roundToInt()) else 10_000
                buildSingleClipDraftJson(
                    width = w,
                    height = h,
                    assetId = "a",
                    assetPath = filename,
                    trackId = "t1",
                    trackKind = "video",
                    clipType = "video",
                    durationMs = durMs,
                    includeSourceIn = true,
                )
            }
        }
    }

    private fun buildSingleClipDraftJson(
        width: Int,
        height: Int,
        assetId: String,
        assetPath: String,
        trackId: String,
        trackKind: String,
        clipType: String,
        durationMs: Int,
        includeSourceIn: Boolean,
    ): String {
        val clip = JSONObject().apply {
            put("id", "c1")
            put("type", clipType)
            put("asset", assetId)
            put(
                "timeline",
                JSONObject().apply {
                    put("start", 0)
                    put("end", durationMs)
                },
            )
            if (includeSourceIn) {
                put("source", JSONObject().apply { put("in", 0) })
            }
        }
        val track = JSONObject().apply {
            put("id", trackId)
            put("kind", trackKind)
            put("clips", JSONArray().apply { put(clip) })
        }
        val root = JSONObject().apply {
            put("version", 2)
            put(
                "canvas",
                JSONObject().apply {
                    put("width", width)
                    put("height", height)
                },
            )
            put(
                "assets",
                JSONObject().apply {
                    put(assetId, JSONObject().apply { put("path", assetPath) })
                },
            )
            put("tracks", JSONArray().apply { put(track) })
        }
        return root.toString()
    }

    private fun buildPlayerConfig(loop: Boolean, muted: Boolean, volume: Float): YACutPlayerConfig =
        YACutPlayerConfig(
            loop = loop,
            initialVolume = volume,
            initialMuted = muted,
            fillMode = YACutFillMode.ASPECT_FIT,
            enableAudio = true,
            allowSilentAudioFallback = true,
        )

    // ---- 断点持久化（cacheDir/yacut_resume/pending_export_checkpoint.json 原子落盘） ----

    private fun checkpointFile(): File =
        File(File(appContext.cacheDir, "yacut_resume"), "pending_export_checkpoint.json")

    private fun savePersistedCheckpoint(record: PersistedExportCheckpoint) {
        runCatching {
            val target = checkpointFile()
            target.parentFile?.mkdirs()
            val obj = JSONObject().apply {
                put("draftPath", record.draftPath)
                if (record.draftJson != null) put("draftJSON", record.draftJson)
                put("presetId", record.presetId)
                put("outputPath", record.outputPath)
                put("checkpointJSON", record.checkpointJson)
                put("progress", record.progress)
            }
            val tmp = File(target.parentFile, "${target.name}.tmp")
            tmp.writeText(obj.toString(), Charsets.UTF_8)
            if (!tmp.renameTo(target)) {
                target.writeText(obj.toString(), Charsets.UTF_8)
                tmp.delete()
            }
        }
    }

    private fun loadPersistedCheckpoint(): PersistedExportCheckpoint? = runCatching {
        val file = checkpointFile()
        if (!file.isFile) return null
        val obj = JSONObject(file.readText(Charsets.UTF_8))
        PersistedExportCheckpoint(
            draftPath = obj.optString("draftPath", ""),
            draftJson = if (obj.has("draftJSON") && !obj.isNull("draftJSON")) obj.getString("draftJSON") else null,
            presetId = obj.optString("presetId", "web_compat_h264"),
            outputPath = obj.optString("outputPath", ""),
            checkpointJson = obj.optString("checkpointJSON", ""),
            progress = obj.optDouble("progress", 0.0),
        )
    }.getOrNull()

    private fun removePersistedCheckpointFile() {
        runCatching { checkpointFile().delete() }
    }

    private fun clearPersistedCheckpoint(discardFiles: Boolean) {
        if (discardFiles) {
            loadPersistedCheckpoint()?.let { persisted ->
                runCatching {
                    val cp = YACutExportCheckpoint.fromJson(persisted.checkpointJson)
                    YACutExporter.discardCheckpoint(cp)
                }
            }
        }
        removePersistedCheckpointFile()
    }

    companion object {
        private fun clampedEvenCanvas(width: Int, height: Int, maxSide: Int): Pair<Int, Int> {
            var w = if (width > 0) width else 1280
            var h = if (height > 0) height else 720
            val maxDim = max(w, h)
            if (maxDim > maxSide) {
                val scale = maxSide.toDouble() / maxDim.toDouble()
                w = max(2, (w * scale).toInt())
                h = max(2, (h * scale).toInt())
            }
            w = max(2, w and 1.inv())
            h = max(2, h and 1.inv())
            return w to h
        }

        fun formatTimecode(ms: Double): String {
            val totalMs = max(0, ms.roundToInt())
            val hours = totalMs / 3_600_000
            val minutes = (totalMs / 60_000) % 60
            val seconds = (totalMs / 1_000) % 60
            val millis = totalMs % 1_000
            return if (hours > 0) {
                String.format(Locale.US, "%02d:%02d:%02d.%03d", hours, minutes, seconds, millis)
            } else {
                String.format(Locale.US, "%02d:%02d.%03d", minutes, seconds, millis)
            }
        }
    }
}
