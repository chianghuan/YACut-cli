// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import android.app.Application
import android.net.Uri
import android.view.Surface
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

class PreviewViewModel(application: Application) : AndroidViewModel(application) {
    val exportPresets: List<ExportPresetOption> = listOf(
        ExportPresetOption(
            id = "web_compat_h264",
            title = "H.264 通用兼容 (MP4)",
            detail = "BT.709 SDR · 8-bit · 最高兼容性",
            fileExtension = "mp4",
        ),
        ExportPresetOption(
            id = "youtube_1080p_sdr",
            title = "1080p SDR 标准交付",
            detail = "H.264 · -14 LUFS 响度归一",
            fileExtension = "mp4",
        ),
        ExportPresetOption(
            id = "tiktok_1080p_vertical",
            title = "1080p 竖屏短视频",
            detail = "H.264 · 移动端社交平台优化",
            fileExtension = "mp4",
        ),
        ExportPresetOption(
            id = "mobile_hdr_hlg",
            title = "移动端 HDR HLG (HEVC)",
            detail = "HEVC 10-bit · BT.2020 HLG",
            fileExtension = "mp4",
        ),
        ExportPresetOption(
            id = "audio_podcast_m4a",
            title = "纯音频播客 (M4A)",
            detail = "AAC · -16 LUFS",
            fileExtension = "m4a",
        ),
    )

    private val appContext = application.applicationContext
    private val engine = PreviewEngine(appContext)
    private val _uiState = MutableStateFlow(PreviewUiState())
    val uiState: StateFlow<PreviewUiState> = _uiState.asStateFlow()

    private data class PendingLoadRequest(
        val path: String,
        val displayTitle: String,
        val autoPlay: Boolean,
    )

    private var samplesReady = false
    private var surfaceReady = false
    private var pendingAutoLoad = true
    private var pendingLoadRequest: PendingLoadRequest? = null

    init {
        engine.onRuntimeStatusChanged = { notice ->
            _uiState.update { it.copy(runtimeNotice = notice) }
            refreshSnapshotNow()
        }
        engine.onExportCheckpointPaused = { progress, _ ->
            _uiState.update {
                it.copy(
                    isExporting = false,
                    isExportResuming = false,
                    isExportPausedForResume = true,
                    exportProgress = progress,
                    exportError = null,
                    exportStatusNote = "导出已在后台安全暂停并保存断点，回到前台将自动无损续导",
                )
            }
        }

        extractSampleData()
        startPollingLoop()
    }

    override fun onCleared() {
        super.onCleared()
        engine.shutdown()
    }

    private fun extractSampleData() {
        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    isLoading = true,
                    loadingMessage = "正在解压内置示例素材…",
                    errorMessage = null,
                )
            }
            val drafts = runCatching {
                SampleDataManager.ensureExtractedAndDiscover(appContext)
            }.getOrElse { err ->
                _uiState.update {
                    it.copy(
                        isLoading = false,
                        errorMessage = "解压内置示例素材失败：${err.localizedMessage ?: err.message}",
                    )
                }
                return@launch
            }

            samplesReady = true
            _uiState.update { it.copy(sampleDrafts = drafts) }
            maybeAutoLoadInitialDraft()
        }
    }

    private fun startPollingLoop() {
        viewModelScope.launch {
            while (isActive) {
                refreshSnapshotNow()
                delay(33L)
            }
        }
    }

    private fun refreshSnapshotNow() {
        val snap = engine.snapshot()
        _uiState.update { state ->
            state.copy(
                snapshot = snap,
                scrubFraction = if (state.isScrubbing) state.scrubFraction else snap.progress,
            )
        }
    }

    fun onSurfaceCreated(surface: Surface, width: Int, height: Int) {
        engine.onSurfaceCreated(surface, width, height)
        surfaceReady = true
        val queued = pendingLoadRequest
        if (queued != null) {
            pendingLoadRequest = null
            pendingAutoLoad = false
            loadFile(path = queued.path, displayTitle = queued.displayTitle, autoPlay = queued.autoPlay)
        } else {
            maybeAutoLoadInitialDraft()
        }
        refreshSnapshotNow()
    }

    fun onSurfaceChanged(surface: Surface, width: Int, height: Int) {
        engine.onSurfaceChanged(surface, width, height)
    }

    /**
     * 必须在 `SurfaceHolder.Callback.surfaceDestroyed` 返回前同步调用！
     */
    fun onSurfaceDestroyedSync() {
        surfaceReady = false
        engine.onSurfaceDestroyedSync()
    }

    private fun maybeAutoLoadInitialDraft() {
        if (!pendingAutoLoad || !samplesReady || !surfaceReady) return
        val drafts = _uiState.value.sampleDrafts
        val preferred = drafts.firstOrNull { it.filename.startsWith("26-") } ?: drafts.firstOrNull()
        if (preferred != null) {
            pendingAutoLoad = false
            loadSampleDraft(preferred, autoPlay = true)
        } else {
            pendingAutoLoad = false
            _uiState.update {
                it.copy(
                    isLoading = false,
                    errorMessage = "未找到内置示例草稿，请点击右上角 + 导入本地视频或图片",
                )
            }
        }
    }

    fun loadSampleDraft(item: SampleDraftItem, autoPlay: Boolean = true) {
        loadFile(path = item.path, displayTitle = item.title, autoPlay = autoPlay)
    }

    fun loadFile(path: String, displayTitle: String, autoPlay: Boolean = true) {
        if (!engine.hasValidSurface()) {
            pendingLoadRequest = PendingLoadRequest(path, displayTitle, autoPlay)
            _uiState.update {
                it.copy(
                    isLoading = true,
                    loadingMessage = "正在等待画布就绪…",
                    errorMessage = null,
                    currentTitle = displayTitle,
                    currentPath = path,
                )
            }
            return
        }
        pendingLoadRequest = null
        _uiState.update {
            it.copy(
                isLoading = true,
                loadingMessage = "正在加载并预热首帧…",
                errorMessage = null,
                warnings = emptyList(),
                currentTitle = displayTitle,
                currentPath = path,
            )
        }

        viewModelScope.launch {
            val (result, snap, hasCheckpoint) = withContext(Dispatchers.IO) {
                val res = engine.loadFile(path = path, autoPlay = autoPlay)
                val s = engine.snapshot()
                val hasCp = res.errorMessage == null && engine.hasPendingExportCheckpoint()
                Triple(res, s, hasCp)
            }

            _uiState.update { state ->
                state.copy(
                    isLoading = false,
                    errorMessage = result.errorMessage,
                    warnings = result.warnings,
                    snapshot = snap,
                    scrubFraction = snap.progress,
                    isExportPausedForResume = if (hasCheckpoint) state.isExportPausedForResume else false,
                    isExportResuming = if (hasCheckpoint) state.isExportResuming else false,
                    exportStatusNote = if (hasCheckpoint) state.exportStatusNote else null,
                )
            }

            if (hasCheckpoint) {
                resumeExportFromCheckpointIfNeeded()
            }
        }
    }

    fun importContentUri(uri: Uri, fallbackTitle: String) {
        _uiState.update {
            it.copy(
                isLoading = true,
                loadingMessage = "正在导入本地素材…",
                errorMessage = null,
            )
        }

        viewModelScope.launch {
            val staged = runCatching {
                MediaStoreSaver.stageContentUri(appContext, uri, fallbackTitle)
            }.getOrElse { err ->
                _uiState.update {
                    it.copy(
                        isLoading = false,
                        errorMessage = "导入素材失败：${err.localizedMessage ?: err.message}",
                    )
                }
                return@launch
            }
            loadFile(path = staged.path, displayTitle = staged.displayTitle, autoPlay = true)
        }
    }

    fun toggleMetricsHud() {
        _uiState.update { it.copy(showMetricsHud = !it.showMetricsHud) }
    }

    fun togglePlayPause() {
        engine.togglePlayPause()
        refreshSnapshotNow()
    }

    fun stopAndRewind() {
        engine.stopAndRewind()
        refreshSnapshotNow()
    }

    fun stepByMs(deltaMs: Double) {
        engine.stepByMs(deltaMs)
        refreshSnapshotNow()
    }

    fun beginScrub(fraction: Double) {
        val clamped = fraction.coerceIn(0.0, 1.0)
        _uiState.update { it.copy(isScrubbing = true, scrubFraction = clamped) }
        engine.beginScrub(clamped)
    }

    fun scrubTo(fraction: Double) {
        val clamped = fraction.coerceIn(0.0, 1.0)
        _uiState.update { it.copy(scrubFraction = clamped) }
        engine.scrubToFraction(clamped)
    }

    fun endScrub(fraction: Double) {
        val clamped = fraction.coerceIn(0.0, 1.0)
        _uiState.update { it.copy(scrubFraction = clamped) }
        engine.endScrub(clamped)
        _uiState.update { it.copy(isScrubbing = false) }
        refreshSnapshotNow()
    }

    fun toggleLoop() {
        val next = !_uiState.value.snapshot.isLooping
        engine.setLoopEnabled(next)
        refreshSnapshotNow()
    }

    fun toggleMute() {
        val next = !_uiState.value.snapshot.isMuted
        engine.setMuted(next)
        refreshSnapshotNow()
    }

    fun setVolume(volume: Float) {
        engine.setVolume(volume)
        refreshSnapshotNow()
    }

    fun handleOnStop() {
        engine.handleOnStop()
        refreshSnapshotNow()
    }

    fun handleTrimMemory(level: Int) {
        engine.handleTrimMemory(level)
        refreshSnapshotNow()
    }

    fun handleOnStart() {
        val hasCheckpoint = engine.handleOnStart()
        refreshSnapshotNow()
        if (hasCheckpoint) {
            resumeExportFromCheckpointIfNeeded()
        }
    }

    fun currentDraftJson(): String = engine.currentDraftJson()

    fun currentPlanDump(): String = engine.currentPlanDump()

    fun startExport(preset: ExportPresetOption) {
        if (_uiState.value.isExporting) return
        val exportsDir = File(appContext.cacheDir, "yacut_exports").apply { mkdirs() }
        val timestamp = System.currentTimeMillis() / 1000L
        val outFile = File(exportsDir, "yacut_${preset.id}_$timestamp.${preset.fileExtension}")

        _uiState.update {
            it.copy(
                isExporting = true,
                isExportResuming = false,
                isExportPausedForResume = false,
                exportStatusNote = null,
                exportProgress = 0.0,
                exportOutputFile = null,
                exportError = null,
                isSavingToGallery = false,
                exportSavedToGallery = false,
                exportSaveMessage = null,
            )
        }

        val started = engine.startExport(
            outputPath = outFile.absolutePath,
            presetName = preset.id,
            onProgress = { progress ->
                _uiState.update { it.copy(exportProgress = progress) }
            },
            onComplete = { outcome ->
                handleExportOutcome(outcome)
            },
        )

        if (!started) {
            _uiState.update {
                it.copy(
                    isExporting = false,
                    exportError = "当前未加载可导出的草稿",
                )
            }
        }
    }

    fun pauseExportToCheckpoint() {
        if (!_uiState.value.isExporting) return
        engine.pauseActiveExportToCheckpoint()
    }

    fun resumeExportFromCheckpointIfNeeded() {
        if (_uiState.value.isExporting || !engine.hasPendingExportCheckpoint()) return
        val info = engine.pendingExportCheckpointInfo()

        _uiState.update {
            it.copy(
                isExporting = true,
                isExportResuming = true,
                isExportPausedForResume = false,
                exportProgress = info?.progress ?: it.exportProgress,
                exportError = null,
                exportStatusNote = "检测到未完成的后台导出断点，正在自动无损续导…",
            )
        }

        val started = engine.resumePendingExport(
            onProgress = { progress ->
                _uiState.update { it.copy(exportProgress = progress) }
            },
            onComplete = { outcome ->
                handleExportOutcome(outcome)
            },
        )

        if (!started) {
            _uiState.update {
                it.copy(
                    isExporting = false,
                    isExportResuming = false,
                    exportStatusNote = null,
                )
            }
        }
    }

    fun cancelExport() {
        engine.cancelExport()
        _uiState.update {
            it.copy(
                isExportPausedForResume = false,
                isExportResuming = false,
                exportStatusNote = null,
            )
        }
    }

    private fun handleExportOutcome(outcome: ExportRunOutcome) {
        when (outcome) {
            is ExportRunOutcome.Completed -> {
                _uiState.update {
                    it.copy(
                        isExporting = false,
                        isExportResuming = false,
                        isExportPausedForResume = false,
                        exportStatusNote = null,
                        exportProgress = 1.0,
                        exportOutputFile = outcome.outputFile,
                        exportError = null,
                    )
                }
                val ext = outcome.outputFile.extension.lowercase()
                if (ext == "mp4" || ext == "mov") {
                    saveVideoToGallery(outcome.outputFile)
                } else {
                    _uiState.update {
                        it.copy(exportSaveMessage = "纯音频文件已导出，可点击下方分享或另存为")
                    }
                }
            }

            is ExportRunOutcome.PausedAtCheckpoint -> {
                _uiState.update {
                    it.copy(
                        isExporting = false,
                        isExportResuming = false,
                        isExportPausedForResume = true,
                        exportProgress = outcome.progress,
                        exportError = null,
                        exportStatusNote = "导出已在后台安全暂停并保存断点，回到前台将自动无损续导",
                    )
                }
            }

            ExportRunOutcome.Cancelled -> {
                _uiState.update {
                    it.copy(
                        isExporting = false,
                        isExportResuming = false,
                        isExportPausedForResume = false,
                        exportStatusNote = null,
                        exportError = "导出已取消",
                    )
                }
            }

            is ExportRunOutcome.Failed -> {
                _uiState.update {
                    it.copy(
                        isExporting = false,
                        isExportResuming = false,
                        isExportPausedForResume = false,
                        exportStatusNote = null,
                        exportError = outcome.message,
                    )
                }
            }
        }
    }

    fun saveVideoToGallery(videoFile: File) {
        _uiState.update {
            it.copy(
                isSavingToGallery = true,
                exportSavedToGallery = false,
                exportSaveMessage = null,
            )
        }
        viewModelScope.launch {
            val result = MediaStoreSaver.saveVideoToGallery(appContext, videoFile)
            _uiState.update {
                it.copy(
                    isSavingToGallery = false,
                    exportSavedToGallery = result.success,
                    exportSaveMessage = result.message,
                )
            }
        }
    }

    fun shareExportedFile(file: File) {
        MediaStoreSaver.shareExportedFile(appContext, file)
    }
}
