// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.preview

import com.yacut.sdk.YACutPerfMetric
import java.io.File

/**
 * App 层预览状态快照（由 App 层 PreviewEngine 组合 YACutEditor / YACutPlayer 状态生成）。
 */
data class PreviewSnapshot(
    val playheadMs: Double = 0.0,
    val durationMs: Double = 0.0,
    val progress: Double = 0.0,
    val isPlaying: Boolean = false,
    val isLooping: Boolean = true,
    val isMuted: Boolean = false,
    val volume: Float = 1.0f,
    val canvasWidth: Int = 0,
    val canvasHeight: Int = 0,
    val fps: Int = 30,
    val presentedFrames: Long = 0L,
    val lastSeekUs: Long = -1L,
    val usingGpu: Boolean = false,
    val audioFallbackSilent: Boolean = false,
    val backendSummary: String = "待加载",
    val formattedTimecode: String = "00:00.000",
    val metrics: List<YACutPerfMetric> = emptyList(),
)

data class ExportPresetOption(
    val id: String,
    val title: String,
    val detail: String,
    val fileExtension: String,
)

/**
 * 导出终态/暂停态结果，用于驱动 ExportSheet 与后台续导。
 */
sealed class ExportRunOutcome {
    data class Completed(val outputFile: File, val presetId: String) : ExportRunOutcome()
    data class PausedAtCheckpoint(
        val progress: Double,
        val presetId: String,
        val outputFile: File,
    ) : ExportRunOutcome()

    data object Cancelled : ExportRunOutcome()
    data class Failed(val message: String) : ExportRunOutcome()
}

data class PreviewUiState(
    val snapshot: PreviewSnapshot = PreviewSnapshot(),
    val currentTitle: String = "YACut Preview",
    val currentPath: String = "",
    val isLoading: Boolean = true,
    val loadingMessage: String = "正在准备内置示例素材…",
    val errorMessage: String? = null,
    val warnings: List<String> = emptyList(),
    val showMetricsHud: Boolean = false,
    val isScrubbing: Boolean = false,
    val scrubFraction: Double = 0.0,
    val runtimeNotice: String? = null,
    val sampleDrafts: List<SampleDraftItem> = emptyList(),
    val isExporting: Boolean = false,
    val isExportResuming: Boolean = false,
    val isExportPausedForResume: Boolean = false,
    val exportStatusNote: String? = null,
    val exportProgress: Double = 0.0,
    val exportOutputFile: File? = null,
    val exportError: String? = null,
    val isSavingToGallery: Boolean = false,
    val exportSavedToGallery: Boolean = false,
    val exportSaveMessage: String? = null,
)
